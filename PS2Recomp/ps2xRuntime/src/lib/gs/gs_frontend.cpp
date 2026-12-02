#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gl_backend.h"
#include "ps2_log.h"
#include "runtime/ps2_memory.h"
#include "ps2_tracy.h"
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace msae_perf
{
    bool enabled();
    void recordGsGif(double ms);
}
void ps2Vif1WorkerSync(uint32_t tag); // ps2_memory.cpp (MSAE_ASYNC_VIF1)
namespace msae_gs
{
    void invalidateFastSubmit();
    void glRegisterRawGifConsumer(GSRasterBackend *backend, void *ctx, void (*cb)(void *, uint8_t, const uint8_t *, uint32_t, uint32_t, uint32_t));
    bool glTryEnqueueRawGif(GSRasterBackend *backend, const uint8_t *data, uint32_t sizeBytes);
    bool glTryEnqueueRawGifNativeUpload(GSRasterBackend *backend,
                                        uint64_t bitbltbuf,
                                        uint64_t trxpos,
                                        uint64_t trxreg,
                                        uint64_t trxdir,
                                        const uint8_t *data,
                                        uint32_t sizeBytes);
    bool glTryEnqueueRawGifClear(GSRasterBackend *backend, uint8_t kind, uint32_t u0, uint32_t u1);
    void glDrainRawGifOnRenderThread(GSRasterBackend *backend);
    uint64_t glGetRawGifWriteCursor(GSRasterBackend *backend);
    void glDrainRawGifUpToOnRenderThread(GSRasterBackend *backend, uint64_t targetWrite);
    void glWaitForRawGifDrain(GSRasterBackend *backend, uint32_t siteId = 0u);
    bool glTryConsumeLocalToHostAsync(GSRasterBackend *backend, uint8_t *dst, uint32_t maxBytes, uint32_t &outBytes);
    void glRecordAsyncGifProfile(GSRasterBackend *backend, uint64_t scanNs, uint64_t enqNs, uint64_t syncFallbackNs);
    bool glTrySubmitPackedTriStrip(
        GSRasterBackend *backend,
        const GSDrawState &state,
        const uint8_t *data,
        uint32_t nloop,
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
}
#include <cstring>
#include <iostream>
#include <sstream>

namespace
{
    static constexpr uint32_t kHostFrameWidth = 640u;

    struct GifProfSig
    {
        uint32_t nreg = 0u;
        uint32_t regs03 = 0u;
        uint64_t tags = 0ull;
        uint64_t loops = 0ull;
    };

    struct GifProfState
    {
        uint64_t totalNs = 0ull;
        uint64_t pktCalls = 0ull;
        uint64_t nativeImgNs = 0ull;
        uint64_t nativeImgCalls = 0ull;
        uint64_t fastAdNs = 0ull;
        uint64_t fastAdTags = 0ull;
        uint64_t fastAdLoops = 0ull;
        uint64_t fastTriTotalNs = 0ull;
        uint64_t fastTriSubmitNs = 0ull;
        uint64_t fastTriTags = 0ull;
        uint64_t fastTriVerts = 0ull;
        uint64_t fastTriSubmits = 0ull;
        uint64_t genPackedNs = 0ull;
        uint64_t genPackedTags = 0ull;
        uint64_t genPackedLoops = 0ull;
        uint64_t reglistNs = 0ull;
        uint64_t reglistTags = 0ull;
        uint64_t reglistLoops = 0ull;
        uint64_t imageNs = 0ull;
        uint64_t imageTags = 0ull;
        uint64_t imageBytes = 0ull;
        GifProfSig sigs[16]{};
        uint32_t sigCount = 0u;
        std::chrono::steady_clock::time_point winStart = std::chrono::steady_clock::now();
    };

    GifProfState &gifProfState()
    {
        static GifProfState s;
        return s;
    }

    void recordGifProfSig(uint32_t nreg, const uint8_t regs[16], uint32_t nloop)
    {
        GifProfState &s = gifProfState();
        const uint32_t r03 = static_cast<uint32_t>(regs[0]) |
                             ((nreg > 1u ? static_cast<uint32_t>(regs[1]) : 0u) << 4u) |
                             ((nreg > 2u ? static_cast<uint32_t>(regs[2]) : 0u) << 8u) |
                             ((nreg > 3u ? static_cast<uint32_t>(regs[3]) : 0u) << 12u);
        for (uint32_t i = 0u; i < s.sigCount; ++i)
        {
            if (s.sigs[i].nreg == nreg && s.sigs[i].regs03 == r03)
            {
                ++s.sigs[i].tags;
                s.sigs[i].loops += nloop;
                return;
            }
        }
        if (s.sigCount < 16u)
        {
            s.sigs[s.sigCount++] = {nreg, r03, 1ull, static_cast<uint64_t>(nloop)};
        }
    }

    void maybeFlushGifProf(bool on)
    {
        if (!on)
            return;
        GifProfState &s = gifProfState();
        if ((s.pktCalls & 0xFFu) != 0ull)
            return;
        const auto now = std::chrono::steady_clock::now();
        const double winSec = std::chrono::duration<double>(now - s.winStart).count();
        if (winSec < 2.0)
            return;
        const uint64_t accounted = s.nativeImgNs + s.fastAdNs + s.fastTriTotalNs + s.genPackedNs + s.reglistNs + s.imageNs;
        const uint64_t overheadNs = (s.totalNs > accounted) ? (s.totalNs - accounted) : 0ull;
        std::fprintf(stderr,
                     "[gif:prof] win=%.2fs pkts=%llu tot=%.1fms | natImg=%.1fms(%llu) fastAD=%.1fms(%llu/%llu) "
                     "fastTri=%.1fms(sub=%.1fms tags=%llu vtx=%llu sub=%llu) genPack=%.1fms(%llu/%llu) "
                     "reglist=%.1fms(%llu/%llu) img=%.1fms(%llu/%lluB) ovhd=%.1fms\n",
                     winSec,
                     static_cast<unsigned long long>(s.pktCalls),
                     static_cast<double>(s.totalNs) * 1.0e-6,
                     static_cast<double>(s.nativeImgNs) * 1.0e-6,
                     static_cast<unsigned long long>(s.nativeImgCalls),
                     static_cast<double>(s.fastAdNs) * 1.0e-6,
                     static_cast<unsigned long long>(s.fastAdTags),
                     static_cast<unsigned long long>(s.fastAdLoops),
                     static_cast<double>(s.fastTriTotalNs) * 1.0e-6,
                     static_cast<double>(s.fastTriSubmitNs) * 1.0e-6,
                     static_cast<unsigned long long>(s.fastTriTags),
                     static_cast<unsigned long long>(s.fastTriVerts),
                     static_cast<unsigned long long>(s.fastTriSubmits),
                     static_cast<double>(s.genPackedNs) * 1.0e-6,
                     static_cast<unsigned long long>(s.genPackedTags),
                     static_cast<unsigned long long>(s.genPackedLoops),
                     static_cast<double>(s.reglistNs) * 1.0e-6,
                     static_cast<unsigned long long>(s.reglistTags),
                     static_cast<unsigned long long>(s.reglistLoops),
                     static_cast<double>(s.imageNs) * 1.0e-6,
                     static_cast<unsigned long long>(s.imageTags),
                     static_cast<unsigned long long>(s.imageBytes),
                     static_cast<double>(overheadNs) * 1.0e-6);
        if (s.sigCount > 0u)
        {
            std::fprintf(stderr, "[gif:prof.sigs]");
            for (uint32_t i = 0u; i < s.sigCount; ++i)
            {
                std::fprintf(stderr, " (n=%u r=0x%04x t=%llu l=%llu)",
                             s.sigs[i].nreg, s.sigs[i].regs03,
                             static_cast<unsigned long long>(s.sigs[i].tags),
                             static_cast<unsigned long long>(s.sigs[i].loops));
            }
            std::fprintf(stderr, "\n");
        }
        std::fflush(stderr);
        s = GifProfState{};
        s.winStart = now;
    }

    GSPrimReg decodePrimRegister(uint64_t value)
    {
        GSPrimReg prim{};
        prim.type = static_cast<GSPrimType>(value & 0x7u);
        prim.iip = ((value >> 3) & 1u) != 0u;
        prim.tme = ((value >> 4) & 1u) != 0u;
        prim.fge = ((value >> 5) & 1u) != 0u;
        prim.abe = ((value >> 6) & 1u) != 0u;
        prim.aa1 = ((value >> 7) & 1u) != 0u;
        prim.fst = ((value >> 8) & 1u) != 0u;
        prim.ctxt = ((value >> 9) & 1u) != 0u;
        prim.fix = ((value >> 10) & 1u) != 0u;
        return prim;
    }

    static inline uint64_t loadLE64(const uint8_t *p)
    {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v;
    }

    struct PackedGifPacketTag
    {
        uint64_t lo = 0u;
        uint64_t hi = 0u;
        uint32_t payloadOffset = 0u;
        uint32_t nloop = 0u;
        uint32_t nreg = 0u;
        uint8_t regs[16]{};
    };

    template <typename Visitor>
    bool visitPackedGifPacket(const uint8_t *data, uint32_t sizeBytes, Visitor &&visitor)
    {
        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            PackedGifPacketTag tag{};
            tag.lo = loadLE64(data + offset);
            tag.hi = loadLE64(data + offset + 8u);

            const uint8_t flg = static_cast<uint8_t>((tag.lo >> 58u) & 0x3u);
            if (flg != GIF_FMT_PACKED)
                return false;

            tag.nloop = static_cast<uint32_t>(tag.lo & 0x7FFFu);
            tag.nreg = static_cast<uint32_t>((tag.lo >> 60u) & 0xFu);
            if (tag.nreg == 0u)
                tag.nreg = 16u;

            const uint64_t payloadBytes64 =
                static_cast<uint64_t>(tag.nloop) * static_cast<uint64_t>(tag.nreg) * 16ull;
            if (payloadBytes64 > 0xFFFFFFFFull)
                return false;

            offset += 16u;
            const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);
            if (payloadBytes > sizeBytes - offset)
                return false;

            tag.payloadOffset = offset;
            for (uint32_t i = 0u; i < tag.nreg; ++i)
                tag.regs[i] = static_cast<uint8_t>((tag.hi >> (i * 4u)) & 0xFu);

            if (!visitor(tag))
                return false;

            offset += payloadBytes;
        }

        return offset == sizeBytes;
    }

    bool validatePackedGifPacket(const uint8_t *data, uint32_t sizeBytes)
    {
        return visitPackedGifPacket(data, sizeBytes, [](const PackedGifPacketTag &)
                                    { return true; });
    }

    std::atomic<uint32_t> s_debugGifPacketCount{0};
    std::atomic<uint32_t> s_debugGsRegisterCount{0};
    std::atomic<uint32_t> s_debugGsPackedVertexCount{0};
    std::atomic<uint32_t> s_debugGsVertexKickCount{0};
    std::atomic<uint32_t> s_debugCopyRegCount{0};
    std::atomic<uint32_t> s_debugTexaWriteCount{0};
    std::atomic<uint32_t> s_debugCvFontUploadCount{0};
    std::atomic<uint32_t> s_debugLocalCopyCount{0};

    thread_local bool s_inAsyncRawGifDrain = false;

    inline bool isAsyncGifEnabled()
    {
        static const bool enabled = []()
        {
            const char *env = std::getenv("MSAE_ASYNC_GIF");
            return !env || std::atoi(env) != 0;
        }();
        return enabled;
    }

    inline void applyGameThreadPrivRegWrite(GSRegisters *privRegs, std::mutex &presentSourceMutex, uint8_t regAddr, uint64_t value)
    {
        if (!privRegs)
            return;
        if (regAddr == GS_REG_SIGNAL)
        {
            const uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFFu);
            const uint32_t mask = static_cast<uint32_t>(value >> 32u);
            const uint32_t lo = static_cast<uint32_t>(privRegs->siglblid & 0xFFFFFFFFu);
            const uint32_t nextLo = (lo & ~mask) | (id & mask);
            privRegs->siglblid = (privRegs->siglblid & 0xFFFFFFFF00000000ULL) | nextLo;
            privRegs->csr.fetch_or(0x1);
        }
        else if (regAddr == GS_REG_FINISH)
        {
            privRegs->csr.fetch_or(0x2);
        }
        else if (regAddr == GS_REG_LABEL)
        {
            const uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFFu);
            const uint32_t mask = static_cast<uint32_t>(value >> 32u);
            const uint32_t hi = static_cast<uint32_t>(privRegs->siglblid >> 32u);
            const uint32_t nextHi = (hi & ~mask) | (id & mask);
            privRegs->siglblid = (static_cast<uint64_t>(nextHi) << 32u) | (privRegs->siglblid & 0xFFFFFFFFu);
        }
        else
        {
            std::lock_guard<std::mutex> pLock(presentSourceMutex);
            if (regAddr == 0x59u) privRegs->dispfb1 = value;
            else if (regAddr == 0x5au) privRegs->display1 = value;
            else if (regAddr == 0x5bu) privRegs->dispfb2 = value;
            else if (regAddr == 0x5cu) privRegs->display2 = value;
            else if (regAddr == 0x5fu) privRegs->bgcolor = value;
        }
    }

    void asyncRawGifConsumerTrampoline(void *ctx, uint8_t kind, const uint8_t *data, uint32_t sizeBytes, uint32_t u0, uint32_t u1)
    {
        struct DrainFlagGuard
        {
            bool prev;
            DrainFlagGuard() : prev(s_inAsyncRawGifDrain) { s_inAsyncRawGifDrain = true; }
            ~DrainFlagGuard() { s_inAsyncRawGifDrain = prev; }
        } guard;
        GS *gs = static_cast<GS *>(ctx);
        if (kind == 0u)
        {
            gs->processGIFPacket(data, sizeBytes);
        }
        else if (kind == 1u)
        {
            gs->clearFramebufferContext(u0, u1);
        }
        else if (kind == 2u)
        {
            gs->clearActiveFramebuffer(u1);
        }
        else if (kind == 3u && data && sizeBytes > 32u)
        {
            uint64_t regs[4]{};
            std::memcpy(regs, data, sizeof(regs));
            gs->uploadImageNative(regs[0], regs[1], regs[2], regs[3], data + 32u, sizeBytes - 32u);
        }
    }

    GSDrawState buildDirectDrawState(
        const GSContext &ctx,
        const GSPrimReg &prim,
        const GSTexaReg &texa,
        const GSTexClutReg &texclut,
        bool pabe,
        uint64_t scanmsk,
        uint64_t dimx,
        uint64_t dthe,
        uint64_t colclamp,
        uint8_t fogR,
        uint8_t fogG,
        uint8_t fogB)
    {
        GSDrawState drawState{};
        drawState.context = ctx;
        drawState.prim = prim;
        drawState.texa = texa;
        drawState.texclut = texclut;
        drawState.pabe = pabe;
        drawState.scanmsk = scanmsk;
        drawState.dimx = dimx;
        drawState.dthe = dthe;
        drawState.colclamp = colclamp;
        drawState.fogR = fogR;
        drawState.fogG = fogG;
        drawState.fogB = fogB;
        drawState.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(ctx.tex0.tw, 10u));
        drawState.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(ctx.tex0.th, 10u));
        const uint64_t tex1 = ctx.tex1;
        const uint8_t mmag = static_cast<uint8_t>((tex1 >> 5u) & 0x1u);
        const uint8_t mmin = static_cast<uint8_t>((tex1 >> 6u) & 0x7u);
        drawState.linearFilter = mmag != 0u || mmin == 1u || (mmin & 0x4u) != 0u;
        return drawState;
    }

    template <typename HeaderT, typename VertexT, typename SubmitFastFn, typename FallbackTransformFn>
    bool processDirectChunkImpl(
        GSRasterBackend *backend,
        std::recursive_mutex &stateMutex,
        std::mutex &presentSourceMutex,
        const GSContext (&ctxArr)[2],
        GSPrimReg &prim,
        const GSTexaReg &texa,
        const GSTexClutReg &texclut,
        bool pabe,
        uint64_t scanmsk,
        uint64_t dimx,
        uint64_t dthe,
        uint64_t colclamp,
        uint8_t fogR,
        uint8_t fogG,
        uint8_t fogB,
        bool &hasPreferredDisplaySource,
        uint32_t preferredDisplayDestFbp,
        bool debugHistoryPaused,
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
        uint8_t curFog,
        const std::function<void(uint64_t)> &writePrimFn,
        const std::function<void(bool)> &vertexKickFn,
        const HeaderT &hdr,
        const VertexT *verts,
        bool fromAsyncDrain,
        SubmitFastFn &&submitFast,
        FallbackTransformFn &&toDirectVert)
    {
        if (!backend || !verts || hdr.vertexCount == 0u)
            return false;

        std::unique_lock<std::recursive_mutex> lock(stateMutex, std::defer_lock);
        if (!fromAsyncDrain)
        {
            lock.lock();
            msae_gs::glWaitForRawGifDrain(backend, 1u);
        }

        struct BackendPacketGuard
        {
            GSRasterBackend *b;
            ~BackendPacketGuard() { b->EndPacket(); }
        } packetGuard{backend};
        backend->BeginPacket();

        curQ = 1.0f;
        if (hdr.pre != 0u)
            writePrimFn(static_cast<uint64_t>(hdr.primReg) & 0x7FFull);

        const bool isFastTri =
            (prim.type == GS_PRIM_TRISTRIP || prim.type == GS_PRIM_TRIANGLE || prim.type == GS_PRIM_TRIFAN) &&
            vtxCount <= 2 &&
            debugHistoryPaused &&
            backend->SupportsDirectHostPresent();

        if (isFastTri)
        {
            const GSContext &ctx = ctxArr[prim.ctxt ? 1 : 0];
            if (hasPreferredDisplaySource && ctx.frame.fbp == preferredDisplayDestFbp)
            {
                std::lock_guard<std::mutex> pLock(presentSourceMutex);
                hasPreferredDisplaySource = false;
            }
            const GSDrawState drawState = buildDirectDrawState(
                ctx, prim, texa, texclut, pabe, scanmsk, dimx, dthe, colclamp, fogR, fogG, fogB);
            return submitFast(drawState);
        }

        // Fallback for non-triangle PRIM when PRE==0 (lossless vertex kick).
        for (uint32_t i = 0u; i < hdr.vertexCount; ++i)
        {
            const msae_gs::DirectStripVertex dv = toDirectVert(verts[i]);
            curS = dv.s;
            curT = dv.t;
            curQ = (dv.q == 0.0f) ? 1.0f : dv.q;
            curR = dv.r;
            curG = dv.g;
            curB = dv.b;
            curA = dv.a;

            GSVertex &vtx = vtxQueue[vtxCount];
            vtx.x = dv.x;
            vtx.y = dv.y;
            vtx.z = static_cast<float>(dv.z);
            vtx.r = curR;
            vtx.g = curG;
            vtx.b = curB;
            vtx.a = curA;
            vtx.q = curQ;
            vtx.s = curS;
            vtx.t = curT;
            vtx.u = curU;
            vtx.v = curV;
            vtx.fog = (hdr.isXyzf2 != 0u) ? dv.fog : curFog;
            vertexKickFn(dv.adc == 0u);
        }
        return true;
    }

    bool processDirectTriStripBody(
        GSRasterBackend *backend,
        std::recursive_mutex &stateMutex,
        std::mutex &presentSourceMutex,
        const GSContext (&ctxArr)[2],
        GSPrimReg &prim,
        const GSTexaReg &texa,
        const GSTexClutReg &texclut,
        bool pabe,
        uint64_t scanmsk,
        uint64_t dimx,
        uint64_t dthe,
        uint64_t colclamp,
        uint8_t fogR,
        uint8_t fogG,
        uint8_t fogB,
        bool &hasPreferredDisplaySource,
        uint32_t preferredDisplayDestFbp,
        bool debugHistoryPaused,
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
        uint8_t curFog,
        const std::function<void(uint64_t)> &writePrimFn,
        const std::function<void(bool)> &vertexKickFn,
        const msae_gs::DirectTriStripHeader &hdr,
        const msae_gs::DirectStripVertex *verts,
        bool fromAsyncDrain)
    {
        return processDirectChunkImpl(
            backend, stateMutex, presentSourceMutex, ctxArr, prim, texa, texclut, pabe,
            scanmsk, dimx, dthe, colclamp, fogR, fogG, fogB, hasPreferredDisplaySource,
            preferredDisplayDestFbp, debugHistoryPaused, vtxQueue, vtxCount, vtxIndex,
            curS, curT, curQ, curR, curG, curB, curA, curU, curV, curFog,
            writePrimFn, vertexKickFn, hdr, verts, fromAsyncDrain,
            [&](const GSDrawState &drawState) -> bool
            {
                return msae_gs::glSubmitDirectTriStrip(
                    backend, drawState, verts, hdr.vertexCount, hdr.isXyzf2 != 0u,
                    vtxQueue, vtxCount, vtxIndex,
                    curS, curT, curQ, curR, curG, curB, curA, curU, curV, curFog);
            },
            [](const msae_gs::DirectStripVertex &dv) noexcept { return dv; });
    }

    bool processGpuVu1ChunkBody(
        GSRasterBackend *backend,
        std::recursive_mutex &stateMutex,
        std::mutex &presentSourceMutex,
        const GSContext (&ctxArr)[2],
        GSPrimReg &prim,
        const GSTexaReg &texa,
        const GSTexClutReg &texclut,
        bool pabe,
        uint64_t scanmsk,
        uint64_t dimx,
        uint64_t dthe,
        uint64_t colclamp,
        uint8_t fogR,
        uint8_t fogG,
        uint8_t fogB,
        bool &hasPreferredDisplaySource,
        uint32_t preferredDisplayDestFbp,
        bool debugHistoryPaused,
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
        uint8_t curFog,
        const std::function<void(uint64_t)> &writePrimFn,
        const std::function<void(bool)> &vertexKickFn,
        const msae_gs::GpuVu1ChunkHeader &hdr,
        const msae_gs::GpuVu1RawVertex *verts,
        bool fromAsyncDrain)
    {
        auto toDirectVert = [&](const msae_gs::GpuVu1RawVertex &rv) noexcept -> msae_gs::DirectStripVertex
        {
            auto bitsToF32 = [](uint32_t u) noexcept -> float
            {
                float f;
                std::memcpy(&f, &u, sizeof(f));
                return f;
            };
            auto f32ToBits = [](float f) noexcept -> uint32_t
            {
                uint32_t u;
                std::memcpy(&u, &f, sizeof(u));
                return u;
            };
            auto clampFinite = [&](float x) noexcept -> float
            {
                return std::min(std::max(x, bitsToF32(0xFF7FFFFFu)), bitsToF32(0x7F7FFFFFu));
            };
            const float px = clampFinite(rv.px);
            const float py = clampFinite(rv.py);
            const float pz = clampFinite(rv.pz);
            const float cx = hdr.mvp[0] * px + hdr.mvp[4] * py + hdr.mvp[8] * pz + hdr.mvp[12];
            const float cy = hdr.mvp[1] * px + hdr.mvp[5] * py + hdr.mvp[9] * pz + hdr.mvp[13];
            const float cz = hdr.mvp[2] * px + hdr.mvp[6] * py + hdr.mvp[10] * pz + hdr.mvp[14];
            const float cw = hdr.mvp[3] * px + hdr.mvp[7] * py + hdr.mvp[11] * pz + hdr.mvp[15];
            const float qVal = (cw == 0.0f)
                                   ? bitsToF32(((0x3F800000u ^ f32ToBits(cw)) & 0x80000000u) | 0x7F7FFFFFu)
                                   : (1.0f / cw);
            const int32_t ix = static_cast<int32_t>(cx * qVal * 16.0f);
            const int32_t iy = static_cast<int32_t>(cy * qVal * 16.0f);
            const uint32_t iz = static_cast<uint32_t>(static_cast<int32_t>(cz * qVal * 16.0f));
            const float fogRaw = std::min(std::max((cw - hdr.fogBias) * hdr.fogScale, 0.0f), 0.99609375f);
            const uint32_t fog12 = static_cast<uint32_t>(static_cast<int32_t>(fogRaw * 4096.0f));
            msae_gs::DirectStripVertex dv{};
            dv.x = static_cast<float>(static_cast<uint16_t>(ix & 0xFFFF)) * (1.0f / 16.0f);
            dv.y = static_cast<float>(static_cast<uint16_t>(iy & 0xFFFF)) * (1.0f / 16.0f);
            dv.z = (hdr.isXyzf2 != 0u) ? ((iz >> 4u) & 0xFFFFFFu) : iz;
            dv.s = (rv.u + hdr.uvBiasX) * qVal;
            dv.t = (rv.v + hdr.uvBiasY) * qVal;
            dv.q = qVal;
            dv.r = rv.r;
            dv.g = rv.g;
            dv.b = rv.b;
            dv.a = rv.a;
            dv.fog = static_cast<uint8_t>((fog12 >> 4u) & 0xFFu);
            dv.adc = rv.adc;
            dv.pad = 0u;
            return dv;
        };
        return processDirectChunkImpl(
            backend, stateMutex, presentSourceMutex, ctxArr, prim, texa, texclut, pabe,
            scanmsk, dimx, dthe, colclamp, fogR, fogG, fogB, hasPreferredDisplaySource,
            preferredDisplayDestFbp, debugHistoryPaused, vtxQueue, vtxCount, vtxIndex,
            curS, curT, curQ, curR, curG, curB, curA, curU, curV, curFog,
            writePrimFn, vertexKickFn, hdr, verts, fromAsyncDrain,
            [&](const GSDrawState &drawState) -> bool
            {
                return msae_gs::glSubmitGpuVu1Chunk(
                    backend, drawState, hdr, verts,
                    vtxQueue, vtxCount, vtxIndex,
                    curS, curT, curQ, curR, curG, curB, curA, curU, curV, curFog);
            },
            toDirectVert);
    }

    std::unique_ptr<GSRasterBackend> createDefaultRasterBackend()
    {
        const char *env = std::getenv("MSAE_GS_BACKEND");
        if (env != nullptr)
        {
            const bool isCpu = (env[0] == 'c' || env[0] == 'C') &&
                               (env[1] == 'p' || env[1] == 'P') &&
                               (env[2] == 'u' || env[2] == 'U') &&
                               env[3] == '\0';
            if (isCpu)
                return std::make_unique<GSCpuBackend>();
        }
        return std::make_unique<GSGlBackend>();
    }
}

#define MSAE_REGISTER_DIRECT_TRISTRIP_FRONTEND()                                                      \
    do {                                                                                              \
        msae_gs::glRegisterDirectTriStripFrontend(                                                    \
            m_backend.get(),                                                                          \
            this,                                                                                     \
            [this](const msae_gs::DirectTriStripHeader &hdr,                                          \
                   const msae_gs::DirectStripVertex *verts,                                           \
                   bool fromAsyncDrain) -> bool                                                       \
            {                                                                                         \
                return processDirectTriStripBody(                                                     \
                    m_backend.get(), m_stateMutex, m_presentSourceMutex, m_ctx, m_prim, m_texa,       \
                    m_texclut, m_pabe, m_scanmsk, m_dimx, m_dthe, m_colclamp, m_fogR, m_fogG, m_fogB, \
                    m_hasPreferredDisplaySource, m_preferredDisplayDestFbp, m_debugHistoryPaused,     \
                    m_vtxQueue, m_vtxCount, m_vtxIndex, m_curS, m_curT, m_curQ, m_curR, m_curG,       \
                    m_curB, m_curA, m_curU, m_curV, m_curFog,                                         \
                    [this](uint64_t primVal) { writeRegisterUnlocked(GS_REG_PRIM, primVal); },        \
                    [this](bool drawing) { vertexKick(drawing); },                                    \
                    hdr, verts, fromAsyncDrain);                                                      \
            });                                                                                       \
        msae_gs::glRegisterGpuVu1ChunkFrontend(                                                       \
            m_backend.get(),                                                                          \
            this,                                                                                     \
            [this](const msae_gs::GpuVu1ChunkHeader &hdr,                                             \
                   const msae_gs::GpuVu1RawVertex *verts,                                             \
                   bool fromAsyncDrain) -> bool                                                       \
            {                                                                                         \
                return processGpuVu1ChunkBody(                                                        \
                    m_backend.get(), m_stateMutex, m_presentSourceMutex, m_ctx, m_prim, m_texa,       \
                    m_texclut, m_pabe, m_scanmsk, m_dimx, m_dthe, m_colclamp, m_fogR, m_fogG, m_fogB, \
                    m_hasPreferredDisplaySource, m_preferredDisplayDestFbp, m_debugHistoryPaused,     \
                    m_vtxQueue, m_vtxCount, m_vtxIndex, m_curS, m_curT, m_curQ, m_curR, m_curG,       \
                    m_curB, m_curA, m_curU, m_curV, m_curFog,                                         \
                    [this](uint64_t primVal) { writeRegisterUnlocked(GS_REG_PRIM, primVal); },        \
                    [this](bool drawing) { vertexKick(drawing); },                                    \
                    hdr, verts, fromAsyncDrain);                                                      \
            });                                                                                       \
    } while (false)

GS::GS()
    : m_backend(createDefaultRasterBackend())
{
    msae_gs::glRegisterRawGifConsumer(m_backend.get(), this, &asyncRawGifConsumerTrampoline);
    MSAE_REGISTER_DIRECT_TRISTRIP_FRONTEND();
    reset();
}

void GS::init(uint8_t *vram, uint32_t vramSize, GSRegisters *privRegs)
{
    m_localMemoryStorage = vram;
    m_localMemorySize = vramSize;
    m_privRegs = privRegs;
    if (!m_backend)
        m_backend = createDefaultRasterBackend();
    msae_gs::glRegisterRawGifConsumer(m_backend.get(), this, &asyncRawGifConsumerTrampoline);
    MSAE_REGISTER_DIRECT_TRISTRIP_FRONTEND();
    m_backend->Initialize(vram, vramSize);
    reset();
}

void GS::reset()
{
    ps2Vif1WorkerSync(2u);
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 7u);
    std::memset(m_ctx, 0, sizeof(m_ctx));
    m_prim = {};
    m_primRegister = {};
    m_prmodeRegister = {};
    m_curR = 0x80;
    m_curG = 0x80;
    m_curB = 0x80;
    m_curA = 0x80;
    m_curQ = 1.0f;
    m_curS = 0.0f;
    m_curT = 0.0f;
    m_curU = 0;
    m_curV = 0;
    m_curFog = 0;
    m_fogR = 0;
    m_fogG = 0;
    m_fogB = 0;
    m_prmodecont = true;
    m_pabe = false;
    m_scanmsk = 0u;
    m_dimx = 0u;
    m_dthe = 0u;
    m_colclamp = 0u;
    m_texa = {0u, false, 0u};
    m_texclut = {0u, 0u, 0u};
    m_bitbltbuf = {};
    m_trxpos = {};
    m_trxreg = {};
    m_trxdir = 3;
    m_vtxCount = 0;
    m_vtxIndex = 0;
    {
        std::lock_guard<std::mutex> pLock(m_presentSourceMutex);
        m_preferredDisplaySourceFrame = {};
        m_preferredDisplayDestFbp = 0;
        m_hasPreferredDisplaySource = false;
    }
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);
        m_backend->Reset();
    }
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame.clear();
        m_hostPresentationWidth = 0u;
        m_hostPresentationHeight = 0u;
        m_hostPresentationDisplayFbp = 0u;
        m_hostPresentationSourceFbp = 0u;
        m_hostPresentationUsedPreferred = false;
        m_hasHostPresentationFrame = false;
    }

    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;
    static const bool s_enableDebugHistory = (std::getenv("MSAE_GS_DEBUG_HISTORY") != nullptr);
    m_debugHistoryPaused = !s_enableDebugHistory;

    for (int i = 0; i < 2; ++i)
    {
        m_ctx[i].frame.fbw = 10;
        m_ctx[i].scissor = {0, 639, 0, 447};
        m_ctx[i].xyoffset = {0, 0};
    }
}

GSContext &GS::activeContext()
{
    return m_ctx[m_prim.ctxt ? 1 : 0];
}

void GS::snapshotVRAM()
{
    // Presentation/debug snapshots run outside m_stateMutex so the EE can keep
    // feeding the GS while a backend performs host-side conversion. Keep the
    // selected backend alive and unswappable for the duration of the call.
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (!m_backend)
        return;
    std::vector<uint8_t> snapshot;
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 8u);
    m_backend->Sync(GSSyncReason::DebugReadback);
    m_backend->SnapshotVram(snapshot);
    std::lock_guard<std::mutex> lock(m_snapshotMutex);
    m_displaySnapshot.swap(snapshot);
}

const uint8_t *GS::lockDisplaySnapshot(uint32_t &outSize)
{
    m_snapshotMutex.lock();
    if (m_displaySnapshot.empty())
    {
        outSize = 0;
        return nullptr;
    }

    outSize = static_cast<uint32_t>(m_displaySnapshot.size());
    return m_displaySnapshot.data();
}

GSDebugSnapshot GS::getDebugSnapshot() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 9u);

    GSDebugSnapshot snapshot{};
    snapshot.ctx[0] = m_ctx[0];
    snapshot.ctx[1] = m_ctx[1];
    snapshot.prim = m_prim;
    snapshot.texa = m_texa;
    snapshot.texclut = m_texclut;
    snapshot.scanmsk = m_scanmsk;
    snapshot.dimx = m_dimx;
    snapshot.dthe = m_dthe;
    snapshot.colclamp = m_colclamp;
    snapshot.bitbltbuf = m_bitbltbuf;
    snapshot.trxpos = m_trxpos;
    snapshot.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    snapshot.trxdir = transfer.direction;
    snapshot.transferX = transfer.x;
    snapshot.transferY = transfer.y;
    snapshot.transferTotalPixels = transfer.totalPixels;
    snapshot.transferCopiedPixels = transfer.copiedPixels;
    snapshot.lastDisplayBaseBytes = m_lastDisplayBaseBytes;
    snapshot.preferredDisplaySourceFrame = m_preferredDisplaySourceFrame;
    snapshot.preferredDisplayDestFbp = m_preferredDisplayDestFbp;
    snapshot.hasPreferredDisplaySource = m_hasPreferredDisplaySource;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        snapshot.hostPresentationWidth = m_hostPresentationWidth;
        snapshot.hostPresentationHeight = m_hostPresentationHeight;
        snapshot.hostPresentationDisplayFbp = m_hostPresentationDisplayFbp;
        snapshot.hostPresentationSourceFbp = m_hostPresentationSourceFbp;
        snapshot.hostPresentationUsedPreferred = m_hostPresentationUsedPreferred;
        snapshot.hasHostPresentationFrame = m_hasHostPresentationFrame;
    }
    snapshot.localToHostPendingBytes = transfer.localToHostPendingBytes;
    return snapshot;
}

std::vector<GSDebugHistoryEntry> GS::getDebugHistory() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 9u);

    std::vector<GSDebugHistoryEntry> out;
    out.reserve(m_debugHistoryCount);
    const size_t first = (m_debugHistoryWrite + kDebugHistoryCapacity - m_debugHistoryCount) % kDebugHistoryCapacity;
    for (size_t i = 0; i < m_debugHistoryCount; ++i)
    {
        out.push_back(m_debugHistory[(first + i) % kDebugHistoryCapacity]);
    }
    return out;
}

void GS::clearDebugHistory()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;
    static const bool s_enableDebugHistory = (std::getenv("MSAE_GS_DEBUG_HISTORY") != nullptr);
    m_debugHistoryPaused = !s_enableDebugHistory;
}

bool GS::isDebugHistoryPaused() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_debugHistoryPaused;
}

void GS::setDebugHistoryPaused(bool paused)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 9u);
    m_debugHistoryPaused = paused;
}

GSDebugHistoryEntry GS::makeDebugEventUnlocked(GSDebugEventKind kind) const
{
    GSDebugHistoryEntry entry{};
    entry.kind = kind;
    entry.prim = m_prim;
    const uint32_t ci = m_prim.ctxt ? 1u : 0u;
    entry.frame = m_ctx[ci].frame;
    entry.zbuf = m_ctx[ci].zbuf;
    entry.tex0 = m_ctx[ci].tex0;
    entry.scissor = m_ctx[ci].scissor;
    entry.test = m_ctx[ci].test;
    entry.alpha = m_ctx[ci].alpha;
    entry.bitbltbuf = m_bitbltbuf;
    entry.trxpos = m_trxpos;
    entry.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    entry.trxdir = transfer.direction;
    entry.transferPixels = transfer.totalPixels;
    return entry;
}

void GS::recordDebugEventUnlocked(GSDebugHistoryEntry entry)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    const uint64_t tick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u;
    if (m_debugLastVsyncTick == UINT64_MAX)
    {
        m_debugLastVsyncTick = tick;
    }
    else if (tick != m_debugLastVsyncTick)
    {
        ++m_debugFrameIndex;
        m_debugLastVsyncTick = tick;
    }

    entry.seq = m_debugNextSeq++;
    entry.vsyncTick = tick;
    entry.frameIndex = m_debugFrameIndex;

    m_debugHistory[m_debugHistoryWrite] = entry;
    m_debugHistoryWrite = (m_debugHistoryWrite + 1u) % kDebugHistoryCapacity;
    if (m_debugHistoryCount < kDebugHistoryCapacity)
    {
        ++m_debugHistoryCount;
    }
}

void GS::recordGifTagDebugEventUnlocked(uint32_t sizeBytes, uint32_t nloop, uint8_t flg, uint32_t nreg)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::GifTag);
    entry.gifSizeBytes = sizeBytes;
    entry.gifNloop = nloop;
    entry.gifFlg = flg;
    entry.gifNreg = static_cast<uint8_t>(std::min<uint32_t>(nreg, 16u));
    recordDebugEventUnlocked(entry);
}

void GS::recordRegisterDebugEventUnlocked(uint8_t regAddr, uint64_t value)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    switch (regAddr)
    {
    case GS_REG_PRIM:
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    case GS_REG_TEXA:
    case GS_REG_TEXCLUT:
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    case GS_REG_BITBLTBUF:
    case GS_REG_TRXPOS:
    case GS_REG_TRXREG:
    case GS_REG_TRXDIR:
        break;
    default:
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Register);
    entry.reg = regAddr;
    entry.regValue = value;
    recordDebugEventUnlocked(entry);
}

void GS::recordDrawDebugEventUnlocked(int vertexCount)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    if (vertexCount <= 0)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Draw);
    entry.vertexCount = static_cast<uint32_t>(vertexCount);

    const int count = std::min(vertexCount, kMaxVerts);
    entry.xMin = entry.xMax = m_vtxQueue[0].x;
    entry.yMin = entry.yMax = m_vtxQueue[0].y;
    entry.zMin = entry.zMax = m_vtxQueue[0].z;
    entry.aMin = entry.aMax = m_vtxQueue[0].a;

    for (int i = 1; i < count; ++i)
    {
        const GSVertex &v = m_vtxQueue[i];
        entry.xMin = std::min(entry.xMin, v.x);
        entry.xMax = std::max(entry.xMax, v.x);
        entry.yMin = std::min(entry.yMin, v.y);
        entry.yMax = std::max(entry.yMax, v.y);
        entry.zMin = std::min(entry.zMin, v.z);
        entry.zMax = std::max(entry.zMax, v.z);
        entry.aMin = std::min(entry.aMin, v.a);
        entry.aMax = std::max(entry.aMax, v.a);
    }

    recordDebugEventUnlocked(entry);
}

void GS::recordTransferDebugEventUnlocked()
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Transfer);
    entry.transferPixels = m_backend ? m_backend->GetTransferSnapshot().totalPixels : 0u;
    recordDebugEventUnlocked(entry);
}

void GS::recordPresentDebugEventUnlocked(uint32_t displayFbp, uint32_t sourceFbp, uint32_t width, uint32_t height, bool usedPreferred)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Present);
    entry.displayFbp = displayFbp;
    entry.sourceFbp = sourceFbp;
    entry.width = width;
    entry.height = height;
    entry.usedPreferred = usedPreferred;
    recordDebugEventUnlocked(entry);
}

bool GS::getPreferredDisplaySource(GSFrameReg &outSource, uint32_t &outDestFbp) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!m_hasPreferredDisplaySource)
    {
        outSource = {};
        outDestFbp = 0u;
        return false;
    }

    outSource = m_preferredDisplaySourceFrame;
    outDestFbp = m_preferredDisplayDestFbp;
    return true;
}

void GS::unlockDisplaySnapshot()
{
    m_snapshotMutex.unlock();
}

uint32_t GS::getLastDisplayBaseBytes() const
{
    return m_lastDisplayBaseBytes;
}

void GS::refreshDisplaySnapshot()
{
    snapshotVRAM();
}

GSPresentationRequest GS::buildPresentationRequestUnlocked() const
{
    GSPresentationRequest request{};
    if (!m_privRegs)
        return request;
    request.pmode = m_privRegs->pmode;
    request.smode2 = m_privRegs->smode2;
    request.dispfb1 = m_privRegs->dispfb1;
    request.display1 = m_privRegs->display1;
    request.dispfb2 = m_privRegs->dispfb2;
    request.display2 = m_privRegs->display2;
    request.bgcolor = m_privRegs->bgcolor;
    request.vsyncTick = m_privRegs->vsyncTick.load(std::memory_order_acquire);
    request.contextFrames[0] = m_ctx[0].frame;
    request.contextFrames[1] = m_ctx[1].frame;
    request.preferredSource = m_preferredDisplaySourceFrame;
    request.preferredDestFbp = m_preferredDisplayDestFbp;
    request.hasPreferredSource = m_hasPreferredDisplaySource;
    return request;
}

bool GS::supportsDirectHostPresentation() const
{
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    return m_backend && m_backend->SupportsDirectHostPresent();
}

bool GS::renderDirectHostPresentation(int hostWidth, int hostHeight)
{
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (!m_backend)
        return false;
    GSPresentationRequest request{};
    uint64_t targetRawW = 0ull;
    {
        std::lock_guard<std::mutex> lock(m_presentSourceMutex);
        if (!m_privRegs)
            return false;
        targetRawW = msae_gs::glGetRawGifWriteCursor(m_backend.get());
        request.pmode = m_privRegs->pmode;
        request.smode2 = m_privRegs->smode2;
        request.dispfb1 = m_privRegs->dispfb1;
        request.display1 = m_privRegs->display1;
        request.dispfb2 = m_privRegs->dispfb2;
        request.display2 = m_privRegs->display2;
        request.bgcolor = m_privRegs->bgcolor;
        request.vsyncTick = m_privRegs->vsyncTick.load(std::memory_order_acquire);
        request.contextFrames[0] = m_ctx[0].frame;
        request.contextFrames[1] = m_ctx[1].frame;
        request.preferredSource = m_preferredDisplaySourceFrame;
        request.preferredDestFbp = m_preferredDisplayDestFbp;
        request.hasPreferredSource = m_hasPreferredDisplaySource;
    }
    msae_gs::glDrainRawGifUpToOnRenderThread(m_backend.get(), targetRawW);
    return m_backend->RenderDirectHostPresent(request, hostWidth, hostHeight);
}

void GS::latchHostPresentationFrame()
{
    GSPresentationRequest request{};
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        if (!m_backend || !m_privRegs)
        {
            std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
            m_hostPresentationFrame.clear();
            m_hasHostPresentationFrame = false;
            m_hostPresentationWidth = m_hostPresentationHeight = 0u;
            return;
        }
        request = buildPresentationRequestUnlocked();
    }

    PresentationFrame frame{};
    {
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Presentation);
            frame = m_backend->Present(request);
        }
    }

    const bool hasFrame = static_cast<bool>(frame);
    const uint32_t displayFbp = frame.displayFbp;
    const uint32_t sourceFbp = frame.sourceFbp;
    const uint32_t width = frame.width;
    const uint32_t height = frame.height;
    const bool usedPreferred = frame.usedPreferred;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame = std::move(frame.pixels);
        m_hostPresentationWidth = width;
        m_hostPresentationHeight = height;
        m_hostPresentationDisplayFbp = displayFbp;
        m_hostPresentationSourceFbp = sourceFbp;
        m_hostPresentationUsedPreferred = usedPreferred;
        m_hasHostPresentationFrame = hasFrame;
    }

    if (hasFrame)
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        recordPresentDebugEventUnlocked(displayFbp, sourceFbp, width, height, usedPreferred);
    }
}

bool GS::copyLatchedHostPresentationFrame(std::vector<uint8_t> &outPixels,
                                          uint32_t &outWidth,
                                          uint32_t &outHeight,
                                          uint32_t *outDisplayFbp,
                                          uint32_t *outSourceFbp,
                                          bool *outUsedPreferred) const
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    if (!m_hasHostPresentationFrame || m_hostPresentationFrame.empty())
    {
        outPixels.clear();
        outWidth = 0u;
        outHeight = 0u;
        if (outDisplayFbp)
            *outDisplayFbp = 0u;
        if (outSourceFbp)
            *outSourceFbp = 0u;
        if (outUsedPreferred)
            *outUsedPreferred = false;
        return false;
    }

    outWidth = m_hostPresentationWidth;
    outHeight = m_hostPresentationHeight;
    if (outDisplayFbp)
        *outDisplayFbp = m_hostPresentationDisplayFbp;
    if (outSourceFbp)
        *outSourceFbp = m_hostPresentationSourceFbp;
    if (outUsedPreferred)
        *outUsedPreferred = m_hostPresentationUsedPreferred;

    const size_t packedRowBytes = static_cast<size_t>(outWidth) * 4u;
    outPixels.resize(packedRowBytes * static_cast<size_t>(outHeight));
    if (outWidth != 0u && outHeight != 0u)
    {
        const size_t sourceRowBytes = static_cast<size_t>(kHostFrameWidth) * 4u;
        for (uint32_t y = 0; y < outHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * sourceRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * packedRowBytes;
            if (srcOffset + packedRowBytes > m_hostPresentationFrame.size() ||
                dstOffset + packedRowBytes > outPixels.size())
            {
                outPixels.clear();
                outWidth = 0u;
                outHeight = 0u;
                if (outDisplayFbp)
                    *outDisplayFbp = 0u;
                if (outSourceFbp)
                    *outSourceFbp = 0u;
                if (outUsedPreferred)
                    *outUsedPreferred = false;
                return false;
            }

            std::memcpy(outPixels.data() + dstOffset,
                        m_hostPresentationFrame.data() + srcOffset,
                        packedRowBytes);
        }
    }
    return true;
}

void GS::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    ps2Vif1WorkerSync(2u);
    PS2_TRACY_ZONE_N("GIF_Process");
    const bool perfOn = msae_perf::enabled();
    static const bool gifProfOn = (std::getenv("MSAE_GIF_PROF") != nullptr);
    const bool s_asyncGifEnabled = isAsyncGifEnabled();
    const bool fromAsyncDrain = s_inAsyncRawGifDrain;
    const bool recordGameGifPerf = perfOn && !fromAsyncDrain;
    const auto perfT0 = (recordGameGifPerf || gifProfOn) ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct GifPerfGuard
    {
        bool on;
        bool profOn;
        std::chrono::steady_clock::time_point t0;
        ~GifPerfGuard()
        {
            if (on || profOn)
            {
                const auto dtNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
                if (on)
                    msae_perf::recordGsGif(static_cast<double>(dtNs) * 1.0e-6);
                if (profOn)
                {
                    GifProfState &s = gifProfState();
                    s.totalNs += static_cast<uint64_t>(dtNs);
                    ++s.pktCalls;
                    maybeFlushGifProf(true);
                }
            }
        }
    } gifPerfGuard{recordGameGifPerf, gifProfOn, perfT0};

    if (!data || sizeBytes < 16 || !m_backend)
        return;

    uint64_t asyncScanNs = 0ull;
    uint64_t asyncEnqNs = 0ull;
    if (!fromAsyncDrain && s_asyncGifEnabled && m_debugHistoryPaused && m_backend->SupportsDirectHostPresent())
    {
        struct PrivRegWrite
        {
            uint8_t reg;
            uint64_t val;
        };
        PrivRegWrite privWrites[64];
        uint32_t numPrivWrites = 0u;
        bool needsSync = false;

        const auto st0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        uint32_t scanOff = 0u;
        while (scanOff + 16u <= sizeBytes)
        {
            const uint64_t tagLo = loadLE64(data + scanOff);
            const uint64_t tagHi = loadLE64(data + scanOff + 8u);
            scanOff += 16u;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58u) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            if (flg == GIF_FMT_IMAGE || flg == GIF_FMT_DISABLED)
            {
                const uint64_t bytes = static_cast<uint64_t>(nloop) * 16ull;
                scanOff = (scanOff + bytes <= sizeBytes) ? static_cast<uint32_t>(scanOff + bytes) : sizeBytes;
            }
            else if (flg == GIF_FMT_REGLIST)
            {
                needsSync = true;
                break;
            }
            else // GIF_FMT_PACKED
            {
                const uint64_t bytes = static_cast<uint64_t>(nloop) * static_cast<uint64_t>(nreg) * 16ull;
                if (nreg == 1u && (tagHi & 0xFu) == 0xEu)
                {
                    const uint32_t availLoops = std::min<uint32_t>(nloop, (sizeBytes - scanOff) / 16u);
                    for (uint32_t loop = 0u; loop < availLoops; ++loop)
                    {
                        const uint8_t addr = data[scanOff + 8u];
                        if (addr >= 0x59u)
                        {
                            if (addr == GS_REG_SIGNAL || addr == GS_REG_FINISH || addr == GS_REG_LABEL ||
                                addr <= 0x5cu || addr == 0x5fu)
                            {
                                if (numPrivWrites < 64u)
                                    privWrites[numPrivWrites++] = {addr, loadLE64(data + scanOff)};
                                else
                                {
                                    needsSync = true;
                                    break;
                                }
                            }
                        }
                        scanOff += 16u;
                    }
                    if (needsSync || availLoops < nloop)
                        break;
                }
                else
                {
                    scanOff = (scanOff + bytes <= sizeBytes) ? static_cast<uint32_t>(scanOff + bytes) : sizeBytes;
                }
            }
        }
        if (perfOn)
            asyncScanNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - st0).count());

        bool enqueued = false;
        if (!needsSync)
        {
            const auto et0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            enqueued = msae_gs::glTryEnqueueRawGif(m_backend.get(), data, sizeBytes);
            if (perfOn)
                asyncEnqNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - et0).count());
        }
        if (enqueued)
        {
            if (numPrivWrites > 0u && m_privRegs)
            {
                for (uint32_t i = 0u; i < numPrivWrites; ++i)
                    applyGameThreadPrivRegWrite(m_privRegs, m_presentSourceMutex, privWrites[i].reg, privWrites[i].val);
            }
            if (perfOn)
                msae_gs::glRecordAsyncGifProfile(m_backend.get(), asyncScanNs, asyncEnqNs, 0ull);
            return;
        }
    }

    std::unique_lock<std::recursive_mutex> lock(m_stateMutex, std::defer_lock);
    if (!fromAsyncDrain)
        lock.lock();

    struct SyncFallbackProfGuard
    {
        bool active;
        GSRasterBackend *backend;
        uint64_t scanNs;
        uint64_t enqNs;
        std::chrono::steady_clock::time_point t0;
        ~SyncFallbackProfGuard()
        {
            if (active)
            {
                const uint64_t syncNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                msae_gs::glRecordAsyncGifProfile(backend, scanNs, enqNs, syncNs);
            }
        }
    } syncFallbackProf{perfOn && !fromAsyncDrain && s_asyncGifEnabled && m_debugHistoryPaused && m_backend->SupportsDirectHostPresent(),
                       m_backend.get(), asyncScanNs, asyncEnqNs,
                       (perfOn && !fromAsyncDrain) ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}};

    if (!fromAsyncDrain)
        msae_gs::glWaitForRawGifDrain(m_backend.get(), 1u);

    struct BackendPacketGuard
    {
        GSRasterBackend *backend;
        ~BackendPacketGuard() { backend->EndPacket(); }
    } packetGuard{m_backend.get()};
    m_backend->BeginPacket();

    if (sizeBytes >= 16u &&
        (((loadLE64(data) >> 58u) & 3u) == GIF_FMT_PACKED) &&
        (((loadLE64(data) >> 60u) & 0xFu) == 1u) &&
        ((loadLE64(data + 8u) & 0xFu) == 0xEu))
    {
        const auto nt0 = gifProfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const bool handledNat = tryProcessNativeImageUploadPacket(data, sizeBytes);
        if (gifProfOn && handledNat)
        {
            GifProfState &s = gifProfState();
            s.nativeImgNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - nt0).count());
            ++s.nativeImgCalls;
        }
        if (handledNat)
            return;
    }

    PS2_IF_AGRESSIVE_LOGS({
        if (s_debugGifPacketCount.load(std::memory_order_relaxed) < 48u)
        {
            const uint32_t packetIndex = s_debugGifPacketCount.fetch_add(1, std::memory_order_relaxed);
            if (packetIndex < 48u)
            {
                const uint64_t tagLo = loadLE64(data);
                const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
                const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
                uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
                if (nreg == 0u)
                    nreg = 16u;
                RUNTIME_LOG("[gs:gif] idx=" << packetIndex
                                            << " size=" << sizeBytes
                                            << " nloop=" << nloop
                                            << " flg=" << static_cast<uint32_t>(flg)
                                            << " nreg=" << nreg
                                            << " ctx0fbp=" << m_ctx[0].frame.fbp
                                            << " ctx1fbp=" << m_ctx[1].frame.fbp
                                            << std::endl);
            }
        }
    });

    uint32_t offset = 0;
    while (offset + 16 <= sizeBytes)
    {
        uint64_t tagLo = loadLE64(data + offset);
        uint64_t tagHi = loadLE64(data + offset + 8);
        offset += 16;

        m_curQ = 1.0f;

        uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFF);
        uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3);
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xF);
        if (nreg == 0)
            nreg = 16;

        if (!m_debugHistoryPaused)
            recordGifTagDebugEventUnlocked(sizeBytes, nloop, flg, nreg);

        bool pre = ((tagLo >> 46) & 1) != 0;
        if (pre)
        {
            writeRegisterUnlocked(GS_REG_PRIM, (tagLo >> 47) & 0x7FF);
        }

        uint8_t regs[16];
        for (uint32_t i = 0; i < nreg; ++i)
            regs[i] = static_cast<uint8_t>((tagHi >> (i * 4)) & 0xF);

        if (flg == GIF_FMT_PACKED)
        {
            if (nreg == 1u && regs[0] == 0x0Eu && offset + nloop * 16u <= sizeBytes)
            {
                const auto t0 = gifProfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                for (uint32_t loop = 0u; loop < nloop; ++loop)
                {
                    const uint64_t lo = loadLE64(data + offset);
                    const uint64_t hi = loadLE64(data + offset + 8u);
                    offset += 16u;
                    writeRegisterUnlocked(static_cast<uint8_t>(hi & 0xFFu), lo);
                }
                if (gifProfOn)
                {
                    GifProfState &s = gifProfState();
                    s.fastAdNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                    ++s.fastAdTags;
                    s.fastAdLoops += nloop;
                }
                continue;
            }

            const bool isFastTriVerts =
                nreg == 3u && regs[0] == 0x02u && regs[1] == 0x01u &&
                (regs[2] == 0x04u || regs[2] == 0x05u) &&
                (m_prim.type == GS_PRIM_TRISTRIP || m_prim.type == GS_PRIM_TRIANGLE || m_prim.type == GS_PRIM_TRIFAN) &&
                m_vtxCount <= 2 &&
                offset + nloop * 48u <= sizeBytes;
            if (isFastTriVerts)
            {
                const auto ft0 = gifProfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                if (m_debugHistoryPaused && m_backend->SupportsDirectHostPresent())
                {
                    const GSContext &ctx = m_ctx[m_prim.ctxt ? 1 : 0];
                    if (m_hasPreferredDisplaySource && ctx.frame.fbp == m_preferredDisplayDestFbp)
                    {
                        std::lock_guard<std::mutex> pLock(m_presentSourceMutex);
                        m_hasPreferredDisplaySource = false;
                    }
                    GSDrawState drawState{};
                    drawState.context = ctx;
                    drawState.prim = m_prim;
                    drawState.texa = m_texa;
                    drawState.texclut = m_texclut;
                    drawState.pabe = m_pabe;
                    drawState.scanmsk = m_scanmsk;
                    drawState.dimx = m_dimx;
                    drawState.dthe = m_dthe;
                    drawState.colclamp = m_colclamp;
                    drawState.fogR = m_fogR;
                    drawState.fogG = m_fogG;
                    drawState.fogB = m_fogB;
                    drawState.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(ctx.tex0.tw, 10u));
                    drawState.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(ctx.tex0.th, 10u));
                    const uint64_t tex1 = ctx.tex1;
                    const uint8_t mmag = static_cast<uint8_t>((tex1 >> 5u) & 0x1u);
                    const uint8_t mmin = static_cast<uint8_t>((tex1 >> 6u) & 0x7u);
                    drawState.linearFilter = mmag != 0u || mmin == 1u || (mmin & 0x4u) != 0u;
                    if (msae_gs::glTrySubmitPackedTriStrip(
                            m_backend.get(),
                            drawState,
                            data + offset,
                            nloop,
                            (regs[2] == 0x04u),
                            m_vtxQueue,
                            m_vtxCount,
                            m_vtxIndex,
                            m_curS,
                            m_curT,
                            m_curQ,
                            m_curR,
                            m_curG,
                            m_curB,
                            m_curA,
                            m_curU,
                            m_curV,
                            m_curFog))
                    {
                        offset += nloop * 48u;
                        if (gifProfOn)
                        {
                            GifProfState &s = gifProfState();
                            s.fastTriTotalNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - ft0).count());
                            ++s.fastTriTags;
                            s.fastTriVerts += nloop;
                        }
                        continue;
                    }
                }
                uint64_t localSubmitNs = 0ull;
                uint64_t localSubmits = 0ull;
                msae_gs::invalidateFastSubmit();
                const bool isXyzf2 = (regs[2] == 0x04u);
                GSPrimitiveBatch batchTemplate = buildDrawBatch(0);
                batchTemplate.vertexCount = 3u;
                for (uint32_t loop = 0u; loop < nloop; ++loop)
                {
                    const uint64_t stLo = loadLE64(data + offset);
                    const uint64_t stHi = loadLE64(data + offset + 8u);
                    const uint64_t colLo = loadLE64(data + offset + 16u);
                    const uint64_t colHi = loadLE64(data + offset + 24u);
                    const uint64_t xyzLo = loadLE64(data + offset + 32u);
                    const uint64_t xyzHi = loadLE64(data + offset + 40u);
                    offset += 48u;

                    const uint32_t sBits = static_cast<uint32_t>(stLo & 0xFFFFFFFFu);
                    const uint32_t tBits = static_cast<uint32_t>((stLo >> 32u) & 0xFFFFFFFFu);
                    const uint32_t qBits = static_cast<uint32_t>(stHi & 0xFFFFFFFFu);
                    std::memcpy(&m_curS, &sBits, 4u);
                    std::memcpy(&m_curT, &tBits, 4u);
                    std::memcpy(&m_curQ, &qBits, 4u);
                    if (m_curQ == 0.0f)
                        m_curQ = 1.0f;

                    m_curR = static_cast<uint8_t>(colLo & 0xFFu);
                    m_curG = static_cast<uint8_t>((colLo >> 32u) & 0xFFu);
                    m_curB = static_cast<uint8_t>(colHi & 0xFFu);
                    m_curA = static_cast<uint8_t>((colHi >> 32u) & 0xFFu);

                    const uint16_t vx = static_cast<uint16_t>(xyzLo & 0xFFFFu);
                    const uint16_t vy = static_cast<uint16_t>((xyzLo >> 32u) & 0xFFFFu);
                    const uint32_t vz = isXyzf2
                                            ? static_cast<uint32_t>((xyzHi >> 4u) & 0xFFFFFFu)
                                            : static_cast<uint32_t>(xyzHi & 0xFFFFFFFFu);
                    const uint8_t vfog = isXyzf2
                                             ? static_cast<uint8_t>((xyzHi >> 36u) & 0xFFu)
                                             : m_curFog;
                    const bool drawing = ((xyzHi >> 47u) & 1u) == 0u;

                    GSVertex &vtx = m_vtxQueue[m_vtxCount];
                    vtx.x = static_cast<float>(vx) * (1.0f / 16.0f);
                    vtx.y = static_cast<float>(vy) * (1.0f / 16.0f);
                    vtx.z = static_cast<float>(vz);
                    vtx.r = m_curR;
                    vtx.g = m_curG;
                    vtx.b = m_curB;
                    vtx.a = m_curA;
                    vtx.q = m_curQ;
                    vtx.s = m_curS;
                    vtx.t = m_curT;
                    vtx.u = m_curU;
                    vtx.v = m_curV;
                    vtx.fog = vfog;

                    ++m_vtxCount;
                    ++m_vtxIndex;
                    if (m_vtxCount >= 3)
                    {
                        if (drawing)
                        {
                            if (m_hasPreferredDisplaySource &&
                                batchTemplate.state.context.frame.fbp == m_preferredDisplayDestFbp)
                            {
                                std::lock_guard<std::mutex> pLock(m_presentSourceMutex);
                                m_hasPreferredDisplaySource = false;
                            }
                            batchTemplate.vertices[0] = m_vtxQueue[0];
                            batchTemplate.vertices[1] = m_vtxQueue[1];
                            batchTemplate.vertices[2] = m_vtxQueue[2];
                            if (gifProfOn)
                            {
                                const auto st0 = std::chrono::steady_clock::now();
                                m_backend->Submit(batchTemplate);
                                localSubmitNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - st0).count());
                                ++localSubmits;
                            }
                            else
                            {
                                m_backend->Submit(batchTemplate);
                            }
                            if (!m_debugHistoryPaused)
                                recordDrawDebugEventUnlocked(3);
                        }
                        if (m_prim.type == GS_PRIM_TRIANGLE)
                        {
                            m_vtxCount = 0;
                        }
                        else if (m_prim.type == GS_PRIM_TRISTRIP)
                        {
                            m_vtxQueue[0] = m_vtxQueue[1];
                            m_vtxQueue[1] = m_vtxQueue[2];
                            m_vtxCount = 2;
                        }
                        else
                        {
                            m_vtxQueue[1] = m_vtxQueue[2];
                            m_vtxCount = 2;
                        }
                    }
                }
                if (gifProfOn)
                {
                    GifProfState &s = gifProfState();
                    s.fastTriTotalNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - ft0).count());
                    s.fastTriSubmitNs += localSubmitNs;
                    ++s.fastTriTags;
                    s.fastTriVerts += nloop;
                    s.fastTriSubmits += localSubmits;
                }
                continue;
            }
            const auto gp0 = gifProfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            for (uint32_t loop = 0; loop < nloop; ++loop)
            {
                for (uint32_t r = 0; r < nreg; ++r)
                {
                    if (offset + 16 > sizeBytes)
                    {
                        if (gifProfOn)
                        {
                            GifProfState &s = gifProfState();
                            s.genPackedNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - gp0).count());
                            ++s.genPackedTags;
                            s.genPackedLoops += loop;
                            recordGifProfSig(nreg, regs, loop);
                        }
                        return;
                    }
                    uint64_t lo = loadLE64(data + offset);
                    uint64_t hi = loadLE64(data + offset + 8);
                    offset += 16;
                    writeRegisterPacked(regs[r], lo, hi);
                }
            }
            if (gifProfOn)
            {
                GifProfState &s = gifProfState();
                s.genPackedNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - gp0).count());
                ++s.genPackedTags;
                s.genPackedLoops += nloop;
                recordGifProfSig(nreg, regs, nloop);
            }
        }
        else if (flg == GIF_FMT_REGLIST)
        {
            const auto rl0 = gifProfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            for (uint32_t loop = 0; loop < nloop; ++loop)
            {
                for (uint32_t r = 0; r < nreg; ++r)
                {
                    if (offset + 8 > sizeBytes)
                    {
                        if (gifProfOn)
                        {
                            GifProfState &s = gifProfState();
                            s.reglistNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - rl0).count());
                            ++s.reglistTags;
                            s.reglistLoops += loop;
                        }
                        return;
                    }
                    writeRegisterUnlocked(regs[r], loadLE64(data + offset));
                    offset += 8;
                }
            }
            if ((nloop * nreg) & 1)
                offset += 8;
            if (gifProfOn)
            {
                GifProfState &s = gifProfState();
                s.reglistNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - rl0).count());
                ++s.reglistTags;
                s.reglistLoops += nloop;
            }
        }
        else if (flg == GIF_FMT_IMAGE || flg == GIF_FMT_DISABLED)
        {
            // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
            const auto im0 = gifProfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            uint32_t imageBytes = nloop * 16;
            if (offset + imageBytes > sizeBytes)
                imageBytes = sizeBytes - offset;
            processImageData(data + offset, imageBytes);
            offset += imageBytes;
            if (gifProfOn)
            {
                GifProfState &s = gifProfState();
                s.imageNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - im0).count());
                ++s.imageTags;
                s.imageBytes += imageBytes;
            }
        }
    }
}

bool GS::processNativePackedGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    ps2Vif1WorkerSync(2u);
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 4u);
    if (!data || sizeBytes < 16u || !m_backend)
        return false;

    if (!validatePackedGifPacket(data, sizeBytes))
        return false;

    const bool processed = visitPackedGifPacket(data, sizeBytes, [&](const PackedGifPacketTag &tag)
                                                {
        m_curQ = 1.0f;

        recordGifTagDebugEventUnlocked(sizeBytes, tag.nloop, GIF_FMT_PACKED, tag.nreg);

        const bool pre = ((tag.lo >> 46u) & 1u) != 0u;
        if (pre)
            writeRegisterUnlocked(GS_REG_PRIM, (tag.lo >> 47u) & 0x7FFu);

        uint32_t offset = tag.payloadOffset;
        for (uint32_t loop = 0u; loop < tag.nloop; ++loop)
        {
            for (uint32_t r = 0u; r < tag.nreg; ++r)
            {
                const uint64_t lo = loadLE64(data + offset);
                const uint64_t hi = loadLE64(data + offset + 8u);
                offset += 16u;
                writeRegisterPacked(tag.regs[r], lo, hi);
            }
        }

        return true; });

    if (!processed)
        return false;

    ++m_nativePackedGIFPacketCount;
    return true;
}

void GS::uploadImageNative(uint64_t bitbltbuf,
                           uint64_t trxpos,
                           uint64_t trxreg,
                           uint64_t trxdir,
                           const uint8_t *data,
                           uint32_t sizeBytes)
{
    ps2Vif1WorkerSync(2u);
    const bool fromAsyncDrain = s_inAsyncRawGifDrain;
    std::unique_lock<std::recursive_mutex> lock(m_stateMutex, std::defer_lock);
    if (!fromAsyncDrain)
        lock.lock();
    if (!fromAsyncDrain &&
        isAsyncGifEnabled() &&
        data &&
        sizeBytes > 0u &&
        (trxdir & 3ull) == 0ull &&
        msae_gs::glTryEnqueueRawGifNativeUpload(m_backend.get(), bitbltbuf, trxpos, trxreg, trxdir, data, sizeBytes))
    {
        return;
    }
    if (!fromAsyncDrain)
        msae_gs::glWaitForRawGifDrain(m_backend.get(), 5u);
    uploadImageNativeUnlocked(bitbltbuf, trxpos, trxreg, trxdir, data, sizeBytes);
}

void GS::uploadImageNativeUnlocked(uint64_t bitbltbuf,
                                   uint64_t trxpos,
                                   uint64_t trxreg,
                                   uint64_t trxdir,
                                   const uint8_t *data,
                                   uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0 || !m_backend)
        return;

    const uint32_t nativeDbp = static_cast<uint32_t>(bitbltbuf & 0x3FFFu);
    const uint32_t nativeDbw = static_cast<uint32_t>((bitbltbuf >> 16u) & 0x3Fu);
    const uint32_t nativeDpsm = static_cast<uint32_t>((bitbltbuf >> 32u) & 0x3Fu);
    static int s_nativeUploadDebugCount = 0;
    if (s_nativeUploadDebugCount < 48)
    {
        ++s_nativeUploadDebugCount;
        std::cout << "[gs:native-upload] dbp=" << nativeDbp
                  << " dbw=" << nativeDbw
                  << " dpsm=0x" << std::hex << nativeDpsm << std::dec
                  << " rrw=" << static_cast<uint32_t>(trxreg & 0xFFFu)
                  << " rrh=" << static_cast<uint32_t>((trxreg >> 32u) & 0xFFFu)
                  << " trxdir=" << static_cast<uint32_t>(trxdir & 0x3u)
                  << " bytes=" << sizeBytes
                  << std::endl;
    }

    writeRegisterUnlocked(GS_REG_BITBLTBUF, bitbltbuf);
    writeRegisterUnlocked(GS_REG_TRXPOS, trxpos);
    writeRegisterUnlocked(GS_REG_TRXREG, trxreg);
    writeRegisterUnlocked(GS_REG_TRXDIR, trxdir);
    processImageData(data, sizeBytes);
    ++m_nativeImageUploadCount;
}

bool GS::tryProcessNativeImageUploadPacket(const uint8_t *data, uint32_t sizeBytes)
{
    constexpr uint32_t kSetupRegisters = 4u;
    constexpr uint32_t kPackedAdPayloadBytes = kSetupRegisters * 16u;
    constexpr uint64_t kPackedAdDescriptor = 0x0Eull;

    if (!data || sizeBytes < 16u + kPackedAdPayloadBytes + 16u)
        return false;

    const uint64_t setupTagLo = loadLE64(data);
    const uint64_t setupTagHi = loadLE64(data + 8u);
    const uint32_t setupNloop = static_cast<uint32_t>(setupTagLo & 0x7FFFu);
    const uint8_t setupFlg = static_cast<uint8_t>((setupTagLo >> 58u) & 0x3u);
    uint32_t setupNreg = static_cast<uint32_t>((setupTagLo >> 60u) & 0xFu);
    if (setupNreg == 0u)
        setupNreg = 16u;

    if (setupNloop != kSetupRegisters ||
        setupFlg != GIF_FMT_PACKED ||
        setupNreg != 1u ||
        (setupTagHi & 0xFull) != kPackedAdDescriptor)
    {
        return false;
    }

    uint64_t regs[kSetupRegisters] = {};
    uint32_t offset = 16u;
    constexpr uint8_t expectedRegs[kSetupRegisters] = {
        GS_REG_BITBLTBUF,
        GS_REG_TRXPOS,
        GS_REG_TRXREG,
        GS_REG_TRXDIR,
    };

    for (uint32_t i = 0; i < kSetupRegisters; ++i)
    {
        regs[i] = loadLE64(data + offset);
        const uint64_t reg = loadLE64(data + offset + 8u);
        if ((reg & 0xFFu) != expectedRegs[i])
            return false;
        offset += 16u;
    }

    const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
    const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
    const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
    if (trxdirMode != 0u || rrw == 0u || rrh == 0u)
        return false;

    if (offset + 16u > sizeBytes)
        return false;

    const uint64_t imageTagLo = loadLE64(data + offset);
    const uint8_t imageFlg = static_cast<uint8_t>((imageTagLo >> 58u) & 0x3u);
    const uint32_t imageNloop = static_cast<uint32_t>(imageTagLo & 0x7FFFu);
    if (imageFlg != GIF_FMT_IMAGE || imageNloop == 0u)
        return false;

    offset += 16u;
    const uint64_t imageBytes64 = static_cast<uint64_t>(imageNloop) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);
    if (offset + imageBytes != sizeBytes)
        return false;

    uploadImageNativeUnlocked(regs[0], regs[1], regs[2], regs[3], data + offset, imageBytes);
    return true;
}

void GS::writeRegisterPacked(uint8_t regDesc, uint64_t lo, uint64_t hi)
{
    switch (regDesc)
    {
    case 0x00:
        writeRegisterUnlocked(GS_REG_PRIM, lo & 0x7FF);
        break;
    case 0x01:
        m_curR = static_cast<uint8_t>(lo & 0xFF);
        m_curG = static_cast<uint8_t>((lo >> 32) & 0xFF);
        m_curB = static_cast<uint8_t>(hi & 0xFF);
        m_curA = static_cast<uint8_t>((hi >> 32) & 0xFF);
        break;
    case 0x02:
    {
        uint32_t sBits = static_cast<uint32_t>(lo & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((lo >> 32) & 0xFFFFFFFF);
        uint32_t qBits = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case 0x03:
        m_curU = static_cast<uint16_t>(lo & 0x3FFFu);
        m_curV = static_cast<uint16_t>((lo >> 32) & 0x3FFFu);
        break;
    case 0x04:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>((hi >> 4) & 0xFFFFFF);
        uint8_t f = static_cast<uint8_t>((hi >> 36) & 0xFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            if (s_debugGsPackedVertexCount.load(std::memory_order_relaxed) < 64u)
            {
                const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
                if (debugIndex < 64u)
                {
                    RUNTIME_LOG("[gs:packed-xyzf] idx=" << debugIndex
                                                        << " x=" << x
                                                        << " y=" << y
                                                        << " z=0x" << std::hex << z
                                                        << std::dec
                                                        << " fog=" << static_cast<uint32_t>(f)
                                                        << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                        << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                        << std::endl);
                }
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(x) / 16.0f;
        vtx.y = static_cast<float>(y) / 16.0f;
        vtx.z = static_cast<float>(z);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = f;
        vertexKick(!adk);
        break;
    }
    case 0x05:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            if (s_debugGsPackedVertexCount.load(std::memory_order_relaxed) < 64u)
            {
                const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
                if (debugIndex < 64u)
                {
                    RUNTIME_LOG("[gs:packed-xyz] idx=" << debugIndex
                                                       << " x=" << x
                                                       << " y=" << y
                                                       << " z=0x" << std::hex << z
                                                       << std::dec
                                                       << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                       << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                       << std::endl);
                }
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(x) / 16.0f;
        vtx.y = static_cast<float>(y) / 16.0f;
        vtx.z = static_cast<float>(z);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(!adk);
        break;
    }
    case 0x0A:
        m_curFog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        break;
    case 0x0C:
    {
        PS2_IF_AGRESSIVE_LOGS({
            if (s_debugGsPackedVertexCount.load(std::memory_order_relaxed) < 64u)
            {
                const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
                if (debugIndex < 64u)
                {
                    RUNTIME_LOG("[gs:packed-xyzf3] idx=" << debugIndex
                                                         << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                         << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                         << " kick=0"
                                                         << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                         << std::endl);
                }
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(lo & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<float>((hi >> 4) & 0xFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        vertexKick(false);
        break;
    }
    case 0x0D:
    {
        PS2_IF_AGRESSIVE_LOGS({
            if (s_debugGsPackedVertexCount.load(std::memory_order_relaxed) < 64u)
            {
                const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
                if (debugIndex < 64u)
                {
                    RUNTIME_LOG("[gs:packed-xyz3] idx=" << debugIndex
                                                        << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                        << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                        << " kick=0"
                                                        << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                        << std::endl);
                }
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(lo & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<float>(hi & 0xFFFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(false);
        break;
    }
    case 0x0E:
    {
        uint8_t addr = static_cast<uint8_t>(hi & 0xFF);
        writeRegisterUnlocked(addr, lo);
        break;
    }
    case 0x0F:
        break;
    default:
        writeRegisterUnlocked(regDesc, lo);
        break;
    }
}

namespace
{
    // MSAE_GS_DIGEST=1 -- golden-frame parity oracle. Everything the guest asks the
    // GS to do is folded into two FNV-1a hashes per window (register writes, and the
    // per-vertex data of every submitted primitive). Any change in emulation, VU1
    // code or HLE shows up as a hash difference, so a 60 s run becomes pass/fail
    // without a human looking at the screen. Zero cost when the variable is unset.
    struct GsDigest
    {
        bool enabled = false;
        bool initialized = false;
        uint64_t stateHash = 0xcbf29ce484222325ull;
        uint64_t vertexHash = 0xcbf29ce484222325ull;
        uint64_t draws = 0;
        uint64_t vertices = 0;
        uint64_t writes = 0;
        uint64_t totalFrames = 0;
        uint64_t window = 0;
        std::chrono::steady_clock::time_point last{};
    };

    GsDigest &gsDigest()
    {
        static GsDigest d;
        static bool init = false;
        if (!init)
        {
            init = true;
            const char *env = std::getenv("MSAE_GS_DIGEST");
            d.enabled = env != nullptr && env[0] != '\0' && env[0] != '0';
            d.last = std::chrono::steady_clock::now();
            if (d.enabled)
            {
                std::fprintf(stderr, "[gsdigest] enabled (state+vertex parity oracle)\n");
                std::fflush(stderr);
            }
        }
        return d;
    }

    inline uint64_t gsDigestMix(uint64_t hash, const void *data, size_t size)
    {
        const uint8_t *bytes = static_cast<const uint8_t *>(data);
        for (size_t i = 0; i < size; ++i)
        {
            hash ^= static_cast<uint64_t>(bytes[i]);
            hash *= 0x100000001b3ull;
        }
        return hash;
    }

    void gsDigestMaybeFlush(GsDigest &d)
    {
        // Window on the draw count, not on wall time: a wall-clock window shifts by
        // whole frames whenever boot timing differs, which makes two runs
        // uncomparable even when the emulation is identical.
        constexpr uint64_t kDrawsPerWindow = 2048u;
        if (d.draws < kDrawsPerWindow)
        {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - d.last).count();
        d.last = now;
        std::fprintf(stderr,
                     "[gsdigest] win=%llu draws=%llu verts=%llu writes=%llu state=0x%016llx "
                     "vertex=0x%016llx secs=%.2f\n",
                     static_cast<unsigned long long>(d.window),
                     static_cast<unsigned long long>(d.draws),
                     static_cast<unsigned long long>(d.vertices),
                     static_cast<unsigned long long>(d.writes),
                     static_cast<unsigned long long>(d.stateHash),
                     static_cast<unsigned long long>(d.vertexHash),
                     elapsed);
        std::fflush(stderr);
        ++d.window;
        d.draws = 0;
        d.vertices = 0;
        d.writes = 0;
        // Per-window hashes so two runs are directly comparable; a cumulative hash
        // carries boot-time variation forever.
        d.stateHash = 0xcbf29ce484222325ull;
        d.vertexHash = 0xcbf29ce484222325ull;
    }

    void gsDigestNoteRegister(uint8_t regAddr, uint64_t value)
    {
        GsDigest &d = gsDigest();
        if (!d.enabled)
        {
            return;
        }
        d.stateHash = gsDigestMix(d.stateHash, &regAddr, sizeof(regAddr));
        d.stateHash = gsDigestMix(d.stateHash, &value, sizeof(value));
        ++d.writes;
    }

    void gsDigestNoteBatch(const GSPrimitiveBatch &batch)
    {
        GsDigest &d = gsDigest();
        if (!d.enabled)
        {
            return;
        }
        d.vertexHash = gsDigestMix(d.vertexHash, &batch.vertexCount, sizeof(batch.vertexCount));
        for (uint32_t i = 0; i < batch.vertexCount && i < batch.vertices.size(); ++i)
        {
            const GSVertex &v = batch.vertices[i];
            d.vertexHash = gsDigestMix(d.vertexHash, &v.x, sizeof(v.x));
            d.vertexHash = gsDigestMix(d.vertexHash, &v.y, sizeof(v.y));
            d.vertexHash = gsDigestMix(d.vertexHash, &v.z, sizeof(v.z));
            d.vertexHash = gsDigestMix(d.vertexHash, &v.r, sizeof(v.r));
            d.vertexHash = gsDigestMix(d.vertexHash, &v.g, sizeof(v.g));
            d.vertexHash = gsDigestMix(d.vertexHash, &v.b, sizeof(v.b));
            d.vertexHash = gsDigestMix(d.vertexHash, &v.a, sizeof(v.a));
            d.vertexHash = gsDigestMix(d.vertexHash, &v.q, sizeof(v.q));
            d.vertexHash = gsDigestMix(d.vertexHash, &v.s, sizeof(v.s));
            d.vertexHash = gsDigestMix(d.vertexHash, &v.t, sizeof(v.t));
            d.vertexHash = gsDigestMix(d.vertexHash, &v.u, sizeof(v.u));
            d.vertexHash = gsDigestMix(d.vertexHash, &v.v, sizeof(v.v));
            d.vertexHash = gsDigestMix(d.vertexHash, &v.fog, sizeof(v.fog));
        }
        ++d.draws;
        d.vertices += batch.vertexCount;
        ++d.totalFrames;
        gsDigestMaybeFlush(d);
    }
}

void GS::writeRegister(uint8_t regAddr, uint64_t value)
{
    ps2Vif1WorkerSync(2u);
    gsDigestNoteRegister(regAddr, value);
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!s_inAsyncRawGifDrain && isAsyncGifEnabled() && m_debugHistoryPaused && m_backend &&
        m_backend->SupportsDirectHostPresent())
    {
        const uint64_t pkt[4] = {
            1ull | (1ull << 60u),
            0x0Eull,
            value,
            static_cast<uint64_t>(regAddr)
        };
        if (msae_gs::glTryEnqueueRawGif(m_backend.get(), reinterpret_cast<const uint8_t *>(pkt), sizeof(pkt)))
        {
            if (regAddr == GS_REG_SIGNAL || regAddr == GS_REG_FINISH || regAddr == GS_REG_LABEL ||
                (regAddr >= 0x59u && regAddr <= 0x5cu) || regAddr == 0x5fu)
            {
                applyGameThreadPrivRegWrite(m_privRegs, m_presentSourceMutex, regAddr, value);
            }
            return;
        }
    }
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 2u);
    writeRegisterUnlocked(regAddr, value);
}

void GS::writeRegisterUnlocked(uint8_t regAddr, uint64_t value)
{
    PS2_IF_AGRESSIVE_LOGS({
        const bool interestingReg =
            regAddr == GS_REG_PRIM ||
            regAddr == GS_REG_RGBAQ ||
            regAddr == GS_REG_ST ||
            regAddr == GS_REG_UV ||
            regAddr == GS_REG_XYZ2 ||
            regAddr == GS_REG_XYZ3 ||
            regAddr == GS_REG_XYZF2 ||
            regAddr == GS_REG_XYZF3 ||
            regAddr == GS_REG_TEX0_1 ||
            regAddr == GS_REG_TEX0_2 ||
            regAddr == GS_REG_TEX2_1 ||
            regAddr == GS_REG_TEX2_2 ||
            regAddr == GS_REG_TEXCLUT ||
            regAddr == GS_REG_TEXA ||
            regAddr == GS_REG_XYOFFSET_1 ||
            regAddr == GS_REG_XYOFFSET_2 ||
            regAddr == GS_REG_SCISSOR_1 ||
            regAddr == GS_REG_SCISSOR_2 ||
            regAddr == GS_REG_FRAME_1 ||
            regAddr == GS_REG_FRAME_2 ||
            regAddr == GS_REG_ALPHA_1 ||
            regAddr == GS_REG_ALPHA_2 ||
            regAddr == GS_REG_TEST_1 ||
            regAddr == GS_REG_TEST_2 ||
            regAddr == GS_REG_BITBLTBUF ||
            regAddr == GS_REG_TRXPOS ||
            regAddr == GS_REG_TRXREG ||
            regAddr == GS_REG_TRXDIR;

        if (interestingReg && s_debugGsRegisterCount.load(std::memory_order_relaxed) < 128u)
        {
            const uint32_t debugIndex = s_debugGsRegisterCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 128u)
            {
                RUNTIME_LOG("[gs:reg] idx=" << debugIndex
                                            << " reg=0x" << std::hex << static_cast<uint32_t>(regAddr)
                                            << " value=0x" << value
                                            << std::dec
                                            << std::endl);
            }
        }

        const bool isCopyRelevantReg =
            regAddr == GS_REG_PRIM ||
            regAddr == GS_REG_TEX0_2 ||
            regAddr == GS_REG_TEX1_2 ||
            regAddr == GS_REG_ALPHA_2 ||
            regAddr == GS_REG_TEST_2 ||
            regAddr == GS_REG_PABE ||
            regAddr == GS_REG_FRAME_2 ||
            regAddr == GS_REG_XYOFFSET_2 ||
            regAddr == GS_REG_SCISSOR_2;
        if (isCopyRelevantReg &&
            s_debugCopyRegCount.load(std::memory_order_relaxed) < 64u &&
            s_debugCopyRegCount.fetch_add(1u, std::memory_order_relaxed) < 64u)
        {
            RUNTIME_LOG("[gs:copy-reg] reg=0x"
                        << std::hex << static_cast<uint32_t>(regAddr)
                        << " value=0x" << value
                        << std::dec
                        << " primCtxt=" << static_cast<uint32_t>(m_prim.ctxt)
                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                        << std::endl);
        }
    });

    switch (regAddr)
    {
    case GS_REG_PRIM:
    {
        m_primRegister = decodePrimRegister(value);
        if (m_prmodecont)
        {
            m_prim = m_primRegister;
        }
        else
        {
            // PRIM always selects the primitive topology. With AC=0, all
            // rendering attributes remain sourced from PRMODE.
            m_prim.type = m_primRegister.type;
        }
        m_vtxCount = 0;
        m_vtxIndex = 0;
        break;
    }
    case GS_REG_RGBAQ:
    {
        m_curR = static_cast<uint8_t>(value & 0xFF);
        m_curG = static_cast<uint8_t>((value >> 8) & 0xFF);
        m_curB = static_cast<uint8_t>((value >> 16) & 0xFF);
        m_curA = static_cast<uint8_t>((value >> 24) & 0xFF);
        uint32_t qBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case GS_REG_ST:
    {
        uint32_t sBits = static_cast<uint32_t>(value & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        break;
    }
    case GS_REG_UV:
    {
        m_curU = static_cast<uint16_t>(value & 0x3FFFu);
        m_curV = static_cast<uint16_t>((value >> 16) & 0x3FFFu);
        break;
    }
    case GS_REG_XYZF2:
    case GS_REG_XYZF3:
    {
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(value & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((value >> 16) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((value >> 32) & 0xFFFFFF);
        vtx.fog = static_cast<uint8_t>((value >> 56) & 0xFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vertexKick(regAddr == GS_REG_XYZF2);
        break;
    }
    case GS_REG_XYZ2:
    case GS_REG_XYZ3:
    {
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(value & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((value >> 16) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((value >> 32) & 0xFFFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(regAddr == GS_REG_XYZ2);
        break;
    }
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    {
        int ci = (regAddr == GS_REG_TEX0_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.tbp0 = static_cast<uint32_t>(value & 0x3FFF);
        t.tbw = static_cast<uint8_t>((value >> 14) & 0x3F);
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.tw = static_cast<uint8_t>((value >> 26) & 0xF);
        t.th = static_cast<uint8_t>((value >> 30) & 0xF);
        t.tcc = static_cast<uint8_t>((value >> 34) & 0x1);
        t.tfx = static_cast<uint8_t>((value >> 35) & 0x3);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        m_backend->LoadClut(t, m_texclut);
        break;
    }
    case GS_REG_CLAMP_1:
    case GS_REG_CLAMP_2:
    {
        int ci = (regAddr == GS_REG_CLAMP_2) ? 1 : 0;
        m_ctx[ci].clamp = value;
        break;
    }
    case GS_REG_FOG:
        m_curFog = static_cast<uint8_t>((value >> 56) & 0xFF);
        break;
    case GS_REG_TEX1_1:
    case GS_REG_TEX1_2:
    {
        int ci = (regAddr == GS_REG_TEX1_2) ? 1 : 0;
        m_ctx[ci].tex1 = value;
        break;
    }
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    {
        int ci = (regAddr == GS_REG_TEX2_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        m_backend->LoadClut(t, m_texclut);
        break;
    }
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    {
        int ci = (regAddr == GS_REG_XYOFFSET_2) ? 1 : 0;
        m_ctx[ci].xyoffset.ofx = static_cast<uint16_t>(value & 0xFFFF);
        m_ctx[ci].xyoffset.ofy = static_cast<uint16_t>((value >> 32) & 0xFFFF);
        break;
    }
    case GS_REG_PRMODECONT:
    {
        m_prmodecont = (value & 1) != 0;
        const GSPrimType type = m_primRegister.type;
        m_prim = m_prmodecont ? m_primRegister : m_prmodeRegister;
        m_prim.type = type;
        break;
    }
    case GS_REG_PRMODE:
    {
        m_prmodeRegister = decodePrimRegister(value);
        if (!m_prmodecont)
        {
            const GSPrimType type = m_primRegister.type;
            m_prim = m_prmodeRegister;
            m_prim.type = type;
        }
        break;
    }
    case GS_REG_TEXCLUT:
        m_texclut.cbw = static_cast<uint8_t>(value & 0x3Fu);
        m_texclut.cou = static_cast<uint8_t>((value >> 6) & 0x3Fu);
        m_texclut.cov = static_cast<uint16_t>((value >> 12) & 0x3FFu);
        break;
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    {
        int ci = (regAddr == GS_REG_SCISSOR_2) ? 1 : 0;
        m_ctx[ci].scissor.x0 = static_cast<uint16_t>(value & 0x7FF);
        m_ctx[ci].scissor.x1 = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_ctx[ci].scissor.y0 = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_ctx[ci].scissor.y1 = static_cast<uint16_t>((value >> 48) & 0x7FF);
        break;
    }
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    {
        int ci = (regAddr == GS_REG_ALPHA_2) ? 1 : 0;
        m_ctx[ci].alpha = value;
        break;
    }
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    {
        int ci = (regAddr == GS_REG_TEST_2) ? 1 : 0;
        m_ctx[ci].test = value;
        break;
    }
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    {
        const int ci = (regAddr == GS_REG_FRAME_2) ? 1 : 0;
        const uint32_t fbp = static_cast<uint32_t>(value & 0x1FF);
        const uint32_t fbw = static_cast<uint32_t>((value >> 16) & 0x3F);
        const uint8_t psm = static_cast<uint8_t>((value >> 24) & 0x3F);
        const uint32_t fbmsk = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        GSFrameReg &dst = m_ctx[ci].frame;
        if (dst.fbp != fbp || dst.fbw != fbw || dst.psm != psm || dst.fbmsk != fbmsk)
        {
            std::lock_guard<std::mutex> pLock(m_presentSourceMutex);
            dst.fbp = fbp;
            dst.fbw = fbw;
            dst.psm = psm;
            dst.fbmsk = fbmsk;
        }
        break;
    }
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    {
        int ci = (regAddr == GS_REG_ZBUF_2) ? 1 : 0;
        m_ctx[ci].zbuf.zbp = value & 0x1FF;
        m_ctx[ci].zbuf.psm = ((value >> 24) & 0xF) | 0x30;
        m_ctx[ci].zbuf.zmask = (value >> 32) & 1;
        break;
    }
    case GS_REG_FBA_1:
    case GS_REG_FBA_2:
    {
        int ci = (regAddr == GS_REG_FBA_2) ? 1 : 0;
        m_ctx[ci].fba = value;
        break;
    }
    case GS_REG_BITBLTBUF:
    {
        m_bitbltbuf.sbp = static_cast<uint32_t>(value & 0x3FFF);
        m_bitbltbuf.sbw = static_cast<uint8_t>((value >> 16) & 0x3F);
        m_bitbltbuf.spsm = static_cast<uint8_t>((value >> 24) & 0x3F);
        m_bitbltbuf.dbp = static_cast<uint32_t>((value >> 32) & 0x3FFF);
        m_bitbltbuf.dbw = static_cast<uint8_t>((value >> 48) & 0x3F);
        m_bitbltbuf.dpsm = static_cast<uint8_t>((value >> 56) & 0x3F);
        break;
    }
    case GS_REG_TRXPOS:
    {
        m_trxpos.ssax = static_cast<uint16_t>(value & 0x7FF);
        m_trxpos.ssay = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_trxpos.dsax = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_trxpos.dsay = static_cast<uint16_t>((value >> 48) & 0x7FF);
        m_trxpos.dir = static_cast<uint8_t>((value >> 59) & 0x3);
        break;
    }
    case GS_REG_TRXREG:
    {
        m_trxreg.rrw = static_cast<uint16_t>(value & 0xFFF);
        m_trxreg.rrh = static_cast<uint16_t>((value >> 32) & 0xFFF);
        break;
    }
    case GS_REG_TRXDIR:
    {
        m_trxdir = static_cast<uint32_t>(value & 0x3);

        if (m_backend)
        {
            GSTransferCommand command{};
            command.bitbltbuf = m_bitbltbuf;
            command.trxpos = m_trxpos;
            command.trxreg = m_trxreg;
            command.direction = m_trxdir;
            m_backend->BeginTransfer(command);
        }
        recordTransferDebugEventUnlocked();
        break;
    }
    case GS_REG_HWREG:
    {
        uint8_t buf[8];
        std::memcpy(buf, &value, 8);
        processImageData(buf, 8);
        break;
    }
    case GS_REG_PABE:
        m_pabe = (value & 1u) != 0u;
        break;
    case GS_REG_FOGCOL:
        m_fogR = static_cast<uint8_t>(value & 0xFFu);
        m_fogG = static_cast<uint8_t>((value >> 8) & 0xFFu);
        m_fogB = static_cast<uint8_t>((value >> 16) & 0xFFu);
        break;
    case GS_REG_TEXFLUSH:
        if (m_backend)
            m_backend->TextureFlush();
        break;
    case GS_REG_SCANMSK:
        m_scanmsk = value;
        break;
    case GS_REG_DIMX:
        m_dimx = value;
        break;
    case GS_REG_DTHE:
        m_dthe = value;
        break;
    case GS_REG_COLCLAMP:
        m_colclamp = value;
        break;
    case GS_REG_MIPTBP1_1:
    case GS_REG_MIPTBP1_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP1_2) ? 1 : 0;
        m_ctx[ci].miptbp1 = value;
        break;
    }
    case GS_REG_MIPTBP2_1:
    case GS_REG_MIPTBP2_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP2_2) ? 1 : 0;
        m_ctx[ci].miptbp2 = value;
        break;
    }
    case GS_REG_TEXA:
    {
        m_texa.ta0 = static_cast<uint8_t>(value & 0xFFu);
        m_texa.aem = ((value >> 15) & 0x1u) != 0u;
        m_texa.ta1 = static_cast<uint8_t>((value >> 32) & 0xFFu);
        PS2_IF_AGRESSIVE_LOGS({
            if (s_debugTexaWriteCount.load(std::memory_order_relaxed) < 24u)
            {
                const uint32_t texaIndex = s_debugTexaWriteCount.fetch_add(1u, std::memory_order_relaxed);
                if (texaIndex < 24u)
                {
                    RUNTIME_LOG("[gs:texa] idx=" << texaIndex
                                                 << " value=0x" << std::hex << value
                                                 << " ta0=0x" << ((value >> 0) & 0xFFu)
                                                 << " aem=" << ((value >> 15) & 0x1u)
                                                 << " ta1=0x" << ((value >> 32) & 0xFFu)
                                                 << std::dec
                                                 << std::endl);
                }
            }
        });
        break;
    }
    case GS_REG_SIGNAL:
    {
        if (!s_inAsyncRawGifDrain && m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t lo = static_cast<uint32_t>(m_privRegs->siglblid & 0xFFFFFFFF);
            lo = (lo & ~mask) | (id & mask);
            m_privRegs->siglblid = (m_privRegs->siglblid & 0xFFFFFFFF00000000ULL) | lo;
            m_privRegs->csr.fetch_or(0x1);
        }
        break;
    }
    case GS_REG_FINISH:
    {
        if (m_backend)
        {
            m_backend->Flush();
            if (!s_inAsyncRawGifDrain)
                m_backend->Sync(GSSyncReason::Finish);
        }
        if (!s_inAsyncRawGifDrain && m_privRegs)
            m_privRegs->csr.fetch_or(0x2);
        break;
    }
    case GS_REG_LABEL:
    {
        if (!s_inAsyncRawGifDrain && m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t hi = static_cast<uint32_t>(m_privRegs->siglblid >> 32);
            hi = (hi & ~mask) | (id & mask);
            m_privRegs->siglblid = (static_cast<uint64_t>(hi) << 32) | (m_privRegs->siglblid & 0xFFFFFFFF);
        }
        break;
    }
    case 0x59:
        if (!s_inAsyncRawGifDrain && m_privRegs)
        {
            std::lock_guard<std::mutex> pLock(m_presentSourceMutex);
            m_privRegs->dispfb1 = value;
        }
        break;
    case 0x5a:
        if (!s_inAsyncRawGifDrain && m_privRegs)
        {
            std::lock_guard<std::mutex> pLock(m_presentSourceMutex);
            m_privRegs->display1 = value;
        }
        break;
    case 0x5b:
        if (!s_inAsyncRawGifDrain && m_privRegs)
        {
            std::lock_guard<std::mutex> pLock(m_presentSourceMutex);
            m_privRegs->dispfb2 = value;
        }
        break;
    case 0x5c:
        if (!s_inAsyncRawGifDrain && m_privRegs)
        {
            std::lock_guard<std::mutex> pLock(m_presentSourceMutex);
            m_privRegs->display2 = value;
        }
        break;
    case 0x5f:
        if (!s_inAsyncRawGifDrain && m_privRegs)
        {
            std::lock_guard<std::mutex> pLock(m_presentSourceMutex);
            m_privRegs->bgcolor = value;
        }
        break;
    default:
        break;
    }

    if (!m_debugHistoryPaused)
        recordRegisterDebugEventUnlocked(regAddr, value);
}

void GS::vertexKick(bool drawing)
{
    ++m_vtxCount;
    ++m_vtxIndex;

    PS2_IF_AGRESSIVE_LOGS({
        if (s_debugGsVertexKickCount.load(std::memory_order_relaxed) < 96u)
        {
            const uint32_t debugIndex = s_debugGsVertexKickCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 96u)
            {
                RUNTIME_LOG("[gs:kick] idx=" << debugIndex
                                             << " drawing=" << static_cast<uint32_t>(drawing ? 1u : 0u)
                                             << " prim=" << static_cast<uint32_t>(m_prim.type)
                                             << " vtxCount=" << m_vtxCount
                                             << std::endl);
            }
        }
    });

    int needed = 0;
    switch (m_prim.type)
    {
    case GS_PRIM_POINT:
        needed = 1;
        break;
    case GS_PRIM_LINE:
        needed = 2;
        break;
    case GS_PRIM_LINESTRIP:
        needed = 2;
        break;
    case GS_PRIM_TRIANGLE:
        needed = 3;
        break;
    case GS_PRIM_TRISTRIP:
        needed = 3;
        break;
    case GS_PRIM_TRIFAN:
        needed = 3;
        break;
    case GS_PRIM_SPRITE:
        needed = 2;
        break;
    default:
        return;
    }

    if (m_vtxCount < needed)
        return;

    if (drawing && m_backend)
    {
        GSPrimitiveBatch batch = buildDrawBatch(needed);
        if (m_prim.type == GS_PRIM_SPRITE || m_hasPreferredDisplaySource)
            updatePreferredDisplaySourceForDraw(batch);
        gsDigestNoteBatch(batch);
        m_backend->Submit(batch);
        recordDrawDebugEventUnlocked(needed);
    }

    switch (m_prim.type)
    {
    case GS_PRIM_LINE:
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_SPRITE:
    case GS_PRIM_POINT:
        m_vtxCount = 0;
        break;
    case GS_PRIM_LINESTRIP:
        m_vtxQueue[0] = m_vtxQueue[1];
        m_vtxCount = 1;
        break;
    case GS_PRIM_TRISTRIP:
        m_vtxQueue[0] = m_vtxQueue[1];
        m_vtxQueue[1] = m_vtxQueue[2];
        m_vtxCount = 2;
        break;
    case GS_PRIM_TRIFAN:
        m_vtxQueue[1] = m_vtxQueue[2];
        m_vtxCount = 2;
        break;
    default:
        m_vtxCount = 0;
        break;
    }
}

void GS::processImageData(const uint8_t *data, uint32_t sizeBytes)
{
    static int s_imageDataDebugCount = 0;
    if (s_imageDataDebugCount < 64)
    {
        ++s_imageDataDebugCount;
        std::cout << "[gs:image-data] bytes=" << sizeBytes
                  << " dbp=" << m_bitbltbuf.dbp
                  << " dbw=" << static_cast<uint32_t>(m_bitbltbuf.dbw)
                  << " dpsm=0x" << std::hex << static_cast<uint32_t>(m_bitbltbuf.dpsm) << std::dec
                  << " rrw=" << static_cast<uint32_t>(m_trxreg.rrw)
                  << " rrh=" << static_cast<uint32_t>(m_trxreg.rrh)
                  << " trxdir=" << static_cast<uint32_t>(m_trxdir)
                  << std::endl;
    }
    if (m_backend)
        m_backend->UploadImage(data, sizeBytes);
}


bool GS::clearFramebufferContext(uint32_t contextIndex, uint32_t rgba)
{
    ps2Vif1WorkerSync(2u);
    if (s_inAsyncRawGifDrain)
        return m_backend && m_backend->ClearFramebuffer(m_ctx[(contextIndex != 0u) ? 1 : 0], rgba);
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (isAsyncGifEnabled() && m_debugHistoryPaused && m_backend && m_backend->SupportsDirectHostPresent() &&
        msae_gs::glTryEnqueueRawGifClear(m_backend.get(), 1u, contextIndex, rgba))
    {
        return true;
    }
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 3u);
    return m_backend && m_backend->ClearFramebuffer(m_ctx[(contextIndex != 0u) ? 1 : 0], rgba);
}

bool GS::clearActiveFramebuffer(uint32_t rgba)
{
    ps2Vif1WorkerSync(2u);
    if (s_inAsyncRawGifDrain)
        return m_backend && m_backend->ClearFramebuffer(activeContext(), rgba);
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (isAsyncGifEnabled() && m_debugHistoryPaused && m_backend && m_backend->SupportsDirectHostPresent() &&
        msae_gs::glTryEnqueueRawGifClear(m_backend.get(), 2u, 0u, rgba))
    {
        return true;
    }
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 3u);
    return m_backend && m_backend->ClearFramebuffer(activeContext(), rgba);
}

uint32_t GS::consumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    ps2Vif1WorkerSync(2u);
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    static const bool s_syncStoreImg = (std::getenv("MSAE_SYNC_STOREIMG") != nullptr);
    if (!s_syncStoreImg && !s_inAsyncRawGifDrain && isAsyncGifEnabled() &&
        m_backend && m_backend->SupportsDirectHostPresent())
    {
        uint32_t outBytes = 0u;
        if (msae_gs::glTryConsumeLocalToHostAsync(m_backend.get(), dst, maxBytes, outBytes))
            return outBytes;
    }
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 6u);
    return m_backend ? m_backend->ConsumeLocalToHostBytes(dst, maxBytes) : 0u;
}

void GS::setRasterBackend(std::unique_ptr<GSRasterBackend> backend)
{
    ps2Vif1WorkerSync(2u);
    if (!backend)
        backend = createDefaultRasterBackend();

    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 9u);
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);

        // The external 4 MiB GS allocation is the backend hand-off format.
        // This keeps hot backend replacement deterministic even when a future
        // GPU backend keeps a private/mirrored local-memory representation.
        if (m_localMemoryStorage && m_localMemorySize != 0u)
        {
            std::vector<uint8_t> localMemory;
            m_backend->SnapshotVram(localMemory);
            const size_t bytes = std::min<size_t>(localMemory.size(), m_localMemorySize);
            if (bytes != 0u)
                std::memcpy(m_localMemoryStorage, localMemory.data(), bytes);
        }
    }

    m_backend = std::move(backend);
    msae_gs::glRegisterRawGifConsumer(m_backend.get(), this, &asyncRawGifConsumerTrampoline);
    MSAE_REGISTER_DIRECT_TRISTRIP_FRONTEND();
    m_backend->Initialize(m_localMemoryStorage, m_localMemorySize);
}

uint32_t GS::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    ps2Vif1WorkerSync(2u);
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 8u);
    return m_backend ? m_backend->ReadVram(psm, base, bw, x, y) : 0u;
}

void GS::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    ps2Vif1WorkerSync(2u);
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    msae_gs::glWaitForRawGifDrain(m_backend.get(), 8u);
    if (m_backend)
        m_backend->WriteVram(psm, base, bw, x, y, value);
}

GSPrimitiveBatch GS::buildDrawBatch(int vertexCount) const
{
    GSPrimitiveBatch batch{};
    batch.vertexCount = static_cast<uint8_t>(std::min(vertexCount, 3));
    for (int i = 0; i < batch.vertexCount; ++i)
        batch.vertices[static_cast<size_t>(i)] = m_vtxQueue[i];
    batch.state.context = m_ctx[m_prim.ctxt ? 1 : 0];
    batch.state.prim = m_prim;
    batch.state.texa = m_texa;
    batch.state.texclut = m_texclut;
    batch.state.pabe = m_pabe;
    batch.state.scanmsk = m_scanmsk;
    batch.state.dimx = m_dimx;
    batch.state.dthe = m_dthe;
    batch.state.colclamp = m_colclamp;
    batch.state.fogR = m_fogR;
    batch.state.fogG = m_fogG;
    batch.state.fogB = m_fogB;
    batch.state.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(batch.state.context.tex0.tw, 10u));
    batch.state.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(batch.state.context.tex0.th, 10u));
    const uint64_t tex1 = batch.state.context.tex1;
    const uint8_t mmag = static_cast<uint8_t>((tex1 >> 5u) & 0x1u);
    const uint8_t mmin = static_cast<uint8_t>((tex1 >> 6u) & 0x7u);
    batch.state.linearFilter = mmag != 0u || mmin == 1u || (mmin & 0x4u) != 0u;
    return batch;
}

void GS::updatePreferredDisplaySourceForDraw(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSContext &ctx = state.context;
    if (m_hasPreferredDisplaySource && ctx.frame.fbp == m_preferredDisplayDestFbp)
    {
        std::lock_guard<std::mutex> pLock(m_presentSourceMutex);
        m_hasPreferredDisplaySource = false;
    }
    if (state.prim.type != GS_PRIM_SPRITE || batch.vertexCount < 2u)
        return;

    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    int x0 = static_cast<int>(v0.x) - (ctx.xyoffset.ofx >> 4);
    int y0 = static_cast<int>(v0.y) - (ctx.xyoffset.ofy >> 4);
    int x1 = static_cast<int>(v1.x) - (ctx.xyoffset.ofx >> 4);
    int y1 = static_cast<int>(v1.y) - (ctx.xyoffset.ofy >> 4);
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    const int xEnd = x0 + std::max(1, x1 - x0) - 1;
    const int yEnd = y0 + std::max(1, y1 - y0) - 1;
    const uint8_t alphaMode = static_cast<uint8_t>(ctx.alpha & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((ctx.alpha >> 32u) & 0xFFu);
    const bool displayCopy = state.prim.tme && state.prim.abe && state.prim.fst && state.prim.ctxt &&
                             ctx.frame.fbp != ctx.tex0.tbp0 && alphaMode == 0x64u &&
                             (alphaFix == 0x60u || alphaFix == 0x80u) &&
                             x0 <= 0 && y0 <= 0 && xEnd >= 639 && yEnd >= 447;
    if (displayCopy)
    {
        std::lock_guard<std::mutex> pLock(m_presentSourceMutex);
        m_preferredDisplaySourceFrame = {ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, 0u};
        m_preferredDisplayDestFbp = ctx.frame.fbp;
        m_hasPreferredDisplaySource = true;
    }
}
