#include "runtime/ps2_vu1_hle.h"

#include "ps2_runtime.h"
#include "ps2_tracy.h"
#include "runtime/gs/gs_gl_backend.h"
#include "runtime/ps2_vu1.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <limits>
#include <map>
#include <vector>
#include <mutex>
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#include <emmintrin.h>
#include <xmmintrin.h>
#if defined(__AVX2__)
#include <immintrin.h>
#endif
#endif

extern uint64_t MSAE_vu1LastRunKicks();

namespace ps2_vu1_hle
{
    namespace
    {
        constexpr uint64_t kOverlayAHash = 0x92b9714528fe41cdull;
        constexpr uint32_t kOverlayAEntry = 0x1b40u;
        constexpr uint32_t kBlockBytes = 16u;

        struct State
        {
            bool enabled = false;
            bool cullEnabled = false;
            bool diffEnabled = false;
            uint64_t codeHash = 0;
            bool hashValid = false;

            std::mutex mutex;
            uint64_t mscal = 0;
            uint64_t programMatch = 0;
            uint64_t fastPath = 0;
            uint64_t culled = 0;
            uint64_t culledSkipped = 0;
            uint64_t fallbackMode = 0;
            uint64_t fallbackClip = 0;
            uint64_t fallbackBounds = 0;
            // staged-tag NLOOP distribution: is the 256 cap rejecting real batches?
            uint64_t nloopBuckets[8] = {};
            uint64_t nloopLargePrimOk = 0;
            // staged-tag class that cannot be a tri-strip: candidate for skipping VU1
            int skipNonStrip = 0; // 0=off 1=skip 2=measure only
            uint64_t nonStripSeen = 0;
            uint64_t nonStripSkipped = 0;
            uint64_t nonStripWithKicks = 0;
            bool pendingNonStrip = false;
            // #2 empty batches: model of what 0x1c28+0x1f60 does when count == 0
            bool emptySkipEnabled = false;
            uint64_t emptySeen = 0;
            uint64_t emptyModelMatch = 0;

            float lastOverlayAVp[16] = {};
            float lastOverlayAModel[16] = {};
            bool hasOverlayAShadowMatrices = false;
            uint64_t emptyModelMismatch = 0;
            uint64_t emptySkipped = 0;
            uint32_t emptyPendingX = 0;
            uint32_t emptyPendingY = 0;
            uint32_t emptyPendingStatus = 0;
            bool emptyPending = false;
            std::map<uint32_t, uint64_t> vi04Verts;
            uint64_t emptyTagChanged = 0;
            uint64_t emptyTagSame = 0;
            uint64_t emptyPendingTag = 0;
            float emptyPendingConcat[4][4] = {};
            float emptyPendingGlobals[4][4] = {};
            uint64_t emptyConcatMatch = 0;
            uint64_t emptyConcatMismatch = 0;
            std::map<uint32_t, uint64_t> vi04Histogram;
            std::chrono::steady_clock::time_point lastPrint{};
        };

        State &state()
        {
            static State s;
            static bool initialized = false;
            if (!initialized)
            {
                initialized = true;
                const auto envOn = [](const char *name)
                {
                    const char *v = std::getenv(name);
                    return v != nullptr && v[0] != '\0' && v[0] != '0';
                };
                s.enabled = envOn("MSAE_VU1_HLE");
                s.emptySkipEnabled = envOn("MSAE_VU1_HLE_EMPTY");
                if (const char *mode = std::getenv("MSAE_VU1_HLE_SKIPNONSTRIP"))
                {
                    s.skipNonStrip = (mode[0] == '2') ? 2 : (envOn("MSAE_VU1_HLE_SKIPNONSTRIP") ? 1 : 0);
                }
                s.cullEnabled = envOn("MSAE_VU1_HLE_CULL");
                s.diffEnabled = envOn("MSAE_VU1_HLE_DIFF");
                s.lastPrint = std::chrono::steady_clock::now();
                if (s.enabled)
                {
                    std::fprintf(stderr,
                                 "[vu1:hle] enabled cull=%d diff=%d (overlay A 0x1b40 -> 0x1c28)\n",
                                 s.cullEnabled ? 1 : 0, s.diffEnabled ? 1 : 0);
                    std::fflush(stderr);
                }
            }
            return s;
        }

        uint64_t fnv1a64(const uint8_t *data, size_t size)
        {
            uint64_t hash = 0xcbf29ce484222325ull;
            for (size_t i = 0; i < size; ++i)
            {
                hash ^= static_cast<uint64_t>(data[i]);
                hash *= 0x100000001b3ull;
            }
            return hash;
        }

        // VU1 data memory accessors. LQ/SQ address qwords; ILW/ISW also scale by 16
        // in this emulator (ps2_vu1_lower.cpp), so everything here is byte-addressed
        // from a qword index.
        bool inRange(uint32_t byteOffset, uint32_t size)
        {
            return byteOffset < PS2_VU1_DATA_SIZE &&
                   static_cast<uint64_t>(byteOffset) + size <= static_cast<uint64_t>(PS2_VU1_DATA_SIZE);
        }

        uint32_t readWord(const uint8_t *vu1Data, uint32_t qword, uint32_t lane)
        {
            const uint32_t byteOffset = qword * kBlockBytes + lane * 4u;
            uint32_t value = 0u;
            if (inRange(byteOffset, 4u))
            {
                std::memcpy(&value, vu1Data + byteOffset, sizeof(value));
            }
            return value;
        }

        float readFloat(const uint8_t *vu1Data, uint32_t qword, uint32_t lane)
        {
            const uint32_t bits = readWord(vu1Data, qword, lane);
            float value = 0.0f;
            std::memcpy(&value, &bits, sizeof(value));
            return value;
        }

        void writeWord(uint8_t *vu1Data, uint32_t qword, uint32_t lane, uint32_t value)
        {
            const uint32_t byteOffset = qword * kBlockBytes + lane * 4u;
            if (inRange(byteOffset, 4u))
            {
                std::memcpy(vu1Data + byteOffset, &value, sizeof(value));
            }
        }

        // The vertex count is the NLOOP field of the GIFtag the EE stages at
        // qword `top + 0`. Measured (Pass 2H): (top + 1).x is vertex payload, never a
        // count - it reads 0x1000/0x80060000-style values, which is what produced the
        // bogus "42 % bounds fallback" and the phantom "count == 0 empty batches".
        uint32_t vertexCountOf(const uint8_t *vu1Data, uint32_t top)
        {
            const uint64_t tagLo =
                static_cast<uint64_t>(readWord(vu1Data, top, 0u)) |
                (static_cast<uint64_t>(readWord(vu1Data, top, 1u)) << 32u);
            return static_cast<uint32_t>(tagLo & 0x7FFFu);
        }

        // PRIM from the same staged tag (bits [57:47]).
        uint32_t stagedPrimOf(const uint8_t *vu1Data, uint32_t top)
        {
            const uint64_t tag = static_cast<uint64_t>(readWord(vu1Data, top, 0u)) |
                                 (static_cast<uint64_t>(readWord(vu1Data, top, 1u)) << 32u);
            return static_cast<uint32_t>((tag >> 47u) & 0x7FFu);
        }

        // XGKICK ring cursor: 0x1c28/0x1f60 read ILW.x/ILW.y vi02/vi03, 32(vi00).
        uint32_t kickQword(const uint8_t *vu1Data)
        {
            return readWord(vu1Data, 32u, 0u) & 0x3FFu;
        }

        uint32_t gifPrim(const uint8_t *vu1Data, uint32_t kick)
        {
            const uint32_t byteOffset = kick * kBlockBytes;
            uint64_t tagLo = 0u;
            if (inRange(byteOffset, 8u))
            {
                std::memcpy(&tagLo, vu1Data + byteOffset, sizeof(tagLo));
            }
            return static_cast<uint32_t>((tagLo >> 47) & 0x7FFu);
        }

        // ---- 0x0870 replication ------------------------------------------------
        // 0x0870 transforms the batch header by the matrix in globals 88..91 and
        // runs four CLIP tests against the six planes in globals 22..27. The clip
        // flags end up as:
        //   FCAND 0xaa9000 -> vi02 = 1   (all corners outside one plane -> cull)
        //   FCOR  0xfffaa9 -> vi02 = 0   (any corner inside        -> keep)
        //   else           -> vi02 = 2   (no clip info)
        // Only status 1 lets a batch be dropped without drawing.
        struct ClipProbe
        {
            bool valid = false;
            uint32_t status = 2;
        };

        ClipProbe probeChunkClip(const uint8_t *vu1Data, uint32_t top)
        {
            ClipProbe probe;
            if (vu1Data == nullptr || !inRange(top * kBlockBytes, kBlockBytes))
            {
                return probe;
            }

            // vf09 = LQ 0(vi06): the batch header vector used by 0x0870.
            const float hx = readFloat(vu1Data, top, 0u);
            const float hy = readFloat(vu1Data, top, 1u);
            const float hz = readFloat(vu1Data, top, 2u);
            const float hw = readFloat(vu1Data, top, 3u);

            // vf10 = rows 88..91 dotted with the header.
            float p[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            for (uint32_t row = 0; row < 4u; ++row)
            {
                const float r0 = readFloat(vu1Data, 88u + row, 0u);
                const float r1 = readFloat(vu1Data, 88u + row, 1u);
                const float r2 = readFloat(vu1Data, 88u + row, 2u);
                const float r3 = readFloat(vu1Data, 88u + row, 3u);
                p[row] = r0 * hx + r1 * hy + r2 * hz + r3 * hw;
            }

            // Four clip tests: plane i is (22 + i) with the corner vector built from
            // the transformed point, exactly as 0x0870's MULAx/MADDAy/MADDz sequence.
            uint32_t allOutside = 0xFFFFu;
            uint32_t anyInside = 0u;
            for (uint32_t plane = 0; plane < 4u; ++plane)
            {
                const float a = readFloat(vu1Data, 22u + plane, 0u);
                const float b = readFloat(vu1Data, 22u + plane, 1u);
                const float c = readFloat(vu1Data, 22u + plane, 2u);
                const float d = readFloat(vu1Data, 22u + plane, 3u);
                const float distance = a * p[0] + b * p[1] + c * p[2] + d * p[3];
                // CLIP sets a bit when the vertex is outside that plane.
                if (distance < 0.0f)
                {
                    anyInside = 1u;
                }
                else
                {
                    allOutside &= ~(1u << plane);
                }
            }

            probe.valid = true;
            if (allOutside != 0u && anyInside == 0u)
            {
                probe.status = 1u; // fully clipped away
            }
            else
            {
                probe.status = 0u; // at least one corner inside -> keep
            }
            return probe;
        }

        // ---- temporary empirical probe (Pass 2E step 1) --------------------
        struct ProbeSample
        {
            uint32_t xtop = 0;
            uint32_t count = 0;
            uint32_t kickX = 0;
            uint32_t kickY = 0;
            float mvp[4][4] = {};
            float g28[4] = {};
            float g55[4] = {};
            float g56[4] = {};
            float g57[4] = {};
            float g58[4] = {};
            float g80_87[8][4] = {};
            uint8_t input[6 * 16] = {};
            uint8_t preX[4 * 16] = {};
            uint8_t preY[4 * 16] = {};
            uint32_t suggested = 0;
        };

        struct ProbeState
        {
            bool enabled = false;
            ProbeSample samples[3];
            uint32_t taken = 0;
            uint32_t dumped = 0;
        };

        // ---- kernel-correlation probe (Pass 3) ------------------------------
        // The math of 0x09a0 is proven, but the 3-qwords-per-vertex store pipeline is
        // not: the cursors are pre-incremented, so -3/-1/-4 offsets land one iteration
        // ahead. Capture one batch per distinct mode at MSCAL time, then dump the ring
        // the JIT leaves behind right after *that same* run so every output qword can
        // be correlated against the proven equations.
        struct KernSample
        {
            bool valid = false;
            uint32_t top = 0;
            uint32_t count = 0;
            uint32_t mode = 0;
            uint32_t statusAtEntry = 0;
            uint32_t ringX = 0;
            uint32_t ringY = 0;
            uint64_t kicks = 0;
            uint32_t ringXAfter = 0;
            uint32_t ringYAfter = 0;
            float mvp[4][4] = {};
            float g28[4] = {};
            float g55[4] = {};
            float g56[4] = {};
            float g57[4] = {};
            float g58[4] = {};
            float g80[4] = {};
            float g81[4] = {};
            float g82[4] = {};
            float g83[4] = {};
            float g84[4] = {};
            float g85[4] = {};
            float g86[4] = {};
            float g87[4] = {};
            float pos[16][4] = {};
            uint32_t streamA[8][4] = {}; // raw qwords 62..69 (path A alpha/uv base)
            uint32_t streamB[8][4] = {}; // raw qwords 126..133 (path B alpha/uv base)
            uint32_t preX[16][4] = {};    // ring buffer X before the run
            uint32_t preY[16][4] = {};    // ring buffer Y before the run
        };

        struct KernState
        {
            bool enabled = false;
            bool dumped = false;
            KernSample sample;
            bool pending = false;
            uint32_t taken = 0;
            uint32_t dumps = 0;
            double startDelaySec = 60.0;
            std::chrono::steady_clock::time_point start{};
        };

        KernState &kernState()
        {
            static KernState k;
            static bool initialized = false;
            if (!initialized)
            {
                initialized = true;
                const char *env = std::getenv("MSAE_VU1_KERN_PROBE");
                k.enabled = env != nullptr && env[0] != '\0' && env[0] != '0';
                if (const char *sec = std::getenv("MSAE_VU1_KERN_PROBE_SEC"))
                {
                    const double v = std::atof(sec);
                    if (v >= 0.0 && v < 600.0)
                    {
                        k.startDelaySec = v;
                    }
                }
                k.start = std::chrono::steady_clock::now();
            }
            return k;
        }

        void captureKernelSample(PS2Runtime &runtime, const uint8_t *vu1Data, uint32_t top,
                                 uint32_t count, uint32_t mode)
        {
            KernState &k = kernState();
            if (!k.enabled || count < 1u || count > 16u || k.taken >= 3u)
            {
                return;
            }
            // Modes with bit 1 call the 0x0000 emit helper in the loader instead of the
            // vertex kernel, so only the kernel path can be correlated here.
            if ((mode & 0x0002u) != 0u)
            {
                return;
            }
            // Menus and loading screens run this overlay too; sample the race only.
            if (std::chrono::duration<double>(std::chrono::steady_clock::now() - k.start).count() <
                k.startDelaySec)
            {
                return;
            }
            ++k.taken;

            KernSample &m = k.sample;
            m = KernSample{};
            m.valid = true;
            m.top = top;
            m.count = count;
            m.mode = mode;
            m.statusAtEntry = readWord(vu1Data, 92u, 0u);
            m.ringX = readWord(vu1Data, 32u, 0u) & 0x3FFu;
            m.ringY = readWord(vu1Data, 32u, 1u) & 0x3FFu;
            const VU1State &vu = runtime.vu1().state();
            for (uint32_t c = 0; c < 4u; ++c)
            {
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    m.mvp[c][lane] = vu.vf[c + 1u][lane];
                }
            }
            float *dst[8] = {m.g80, m.g81, m.g82, m.g83, m.g84, m.g85, m.g86, m.g87};
            for (uint32_t g = 0; g < 8u; ++g)
            {
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    dst[g][lane] = readFloat(vu1Data, 80u + g, lane);
                }
            }
            for (uint32_t lane = 0; lane < 4u; ++lane)
            {
                m.g28[lane] = readFloat(vu1Data, 28u, lane);
                m.g55[lane] = readFloat(vu1Data, 55u, lane);
                m.g56[lane] = readFloat(vu1Data, 56u, lane);
                m.g57[lane] = readFloat(vu1Data, 57u, lane);
                m.g58[lane] = readFloat(vu1Data, 58u, lane);
            }
            for (uint32_t i = 0; i < 16u; ++i)
            {
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    m.pos[i][lane] = readFloat(vu1Data, top + 2u + i, lane);
                }
            }
            for (uint32_t q = 0; q < 8u; ++q)
            {
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    m.streamA[q][lane] = readWord(vu1Data, 62u + q, lane);
                    m.streamB[q][lane] = readWord(vu1Data, 126u + q, lane);
                }
            }
            for (uint32_t q = 0; q < 16u; ++q)
            {
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    m.preX[q][lane] = readWord(vu1Data, m.ringX + q, lane);
                    m.preY[q][lane] = readWord(vu1Data, m.ringY + q, lane);
                }
            }
            k.pending = true;
        }

        void dumpKernelSample(const uint8_t *vu1Data)
        {
            KernState &k = kernState();
            const KernSample &m = k.sample;
            const uint32_t xAfter = readWord(vu1Data, 32u, 0u) & 0x3FFu;
            const uint32_t yAfter = readWord(vu1Data, 32u, 1u) & 0x3FFu;
            std::fprintf(stderr,
                         "[vu1:kern] mode=0x%04x count=%u xtop=%u status=%u ring=(%u,%u) "
                         "ring_after=(%u,%u) kicks=%llu\n",
                         m.mode, m.count, m.top, m.statusAtEntry, m.ringX, m.ringY,
                         xAfter, yAfter, static_cast<unsigned long long>(MSAE_vu1LastRunKicks()));
            for (uint32_t c = 0; c < 4u; ++c)
            {
                std::fprintf(stderr, "  mvpc%u = %10.6f %10.6f %10.6f %10.6f\n", c,
                             m.mvp[c][0], m.mvp[c][1], m.mvp[c][2], m.mvp[c][3]);
            }
            std::fprintf(stderr, "  g28 = %10.6f %10.6f %10.6f %10.6f   g55..g58.w = %.6f %.6f %.6f %.6f\n",
                         m.g28[0], m.g28[1], m.g28[2], m.g28[3],
                         m.g55[3], m.g56[3], m.g57[3], m.g58[3]);
            for (uint32_t i = 0; i < 8u && i < m.count; ++i)
            {
                std::fprintf(stderr, "  pos[%u] = %10.5f %10.5f %10.5f %10.5f\n", i,
                             m.pos[i][0], m.pos[i][1], m.pos[i][2], m.pos[i][3]);
                // clip = vf04 + vf01*x + vf02*y + vf03*z, the proven column-major MVP.
                float clip[4] = {m.mvp[0][3], m.mvp[1][3], m.mvp[2][3], m.mvp[3][3]};
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    clip[0] += m.mvp[c][0] * m.pos[i][c];
                    clip[1] += m.mvp[c][1] * m.pos[i][c];
                    clip[2] += m.mvp[c][2] * m.pos[i][c];
                    clip[3] += m.mvp[c][3] * m.pos[i][c];
                }
                const float q = (clip[3] != 0.0f) ? (1.0f / clip[3]) : 0.0f;
                std::fprintf(stderr,
                             "        clip = %10.5f %10.5f %10.5f %10.5f   ndc = %9.4f %9.4f %9.4f\n",
                             clip[0], clip[1], clip[2], clip[3],
                             clip[0] * q, clip[1] * q, clip[2] * q);
            }
            const char *namesA[8] = {"+62", "+63", "+64", "+65", "+66", "+67", "+68", "+69"};
            const char *namesB[8] = {"+126", "+127", "+128", "+129", "+130", "+131", "+132", "+133"};
            for (uint32_t q = 0; q < 8u; ++q)
            {
                std::fprintf(stderr, "  A%5s = %08x %08x %08x %08x\n", namesA[q],
                             m.streamA[q][0], m.streamA[q][1], m.streamA[q][2], m.streamA[q][3]);
                std::fprintf(stderr, "  B%5s = %08x %08x %08x %08x\n", namesB[q],
                             m.streamB[q][0], m.streamB[q][1], m.streamB[q][2], m.streamB[q][3]);
            }
            {
                const uint32_t *w56 = reinterpret_cast<const uint32_t *>(vu1Data + 56u * 16u);
                const uint32_t *w57 = reinterpret_cast<const uint32_t *>(vu1Data + 57u * 16u);
                const uint32_t *w58 = reinterpret_cast<const uint32_t *>(vu1Data + 58u * 16u);
                const uint32_t *w92 = reinterpret_cast<const uint32_t *>(vu1Data + 92u * 16u);
                std::fprintf(stderr, "  g56 = %08x %08x %08x %08x (mode=0x%04x)\n",
                             w56[0], w56[1], w56[2], w56[3], m.mode);
                std::fprintf(stderr, "  g57 = %08x %08x %08x %08x   g58 = %08x %08x %08x %08x\n",
                             w57[0], w57[1], w57[2], w57[3], w58[0], w58[1], w58[2], w58[3]);
                std::fprintf(stderr, "  g92 = %08x %08x %08x %08x\n",
                             w92[0], w92[1], w92[2], w92[3]);
            }
            // The two ring buffers before -> after, so the qwords the kernel writes are
            // unambiguous: [tag][v0: 3 qwords][v1: 3 qwords]...
            const uint32_t qwords = std::min<uint32_t>(m.count * 3u + 2u, 16u);
            const uint32_t addrs[2] = {m.ringX, m.ringY};
            const char *ringName[2] = {"X", "Y"};
            for (uint32_t which = 0; which < 2u; ++which)
            {
                for (uint32_t q = 0; q < qwords; ++q)
                {
                    const uint32_t off = (addrs[which] + q) * 16u;
                    if (off + 16u > PS2_VU1_DATA_SIZE)
                    {
                        break;
                    }
                    const uint32_t *w = reinterpret_cast<const uint32_t *>(vu1Data + off);
                    const float *f = reinterpret_cast<const float *>(vu1Data + off);
                    const uint32_t *pre = (which == 0u) ? m.preX[q] : m.preY[q];
                    const bool same = pre[0] == w[0] && pre[1] == w[1] &&
                                      pre[2] == w[2] && pre[3] == w[3];
                    std::fprintf(stderr,
                                 "  ring%s q%-2u = %08x %08x %08x %08x | %g %g %g %g%s\n",
                                 ringName[which], q, w[0], w[1], w[2], w[3],
                                 static_cast<double>(f[0]), static_cast<double>(f[1]),
                                 static_cast<double>(f[2]), static_cast<double>(f[3]),
                                 same ? "" : "  <- CHANGED");
                    if (!same)
                    {
                        std::fprintf(stderr, "            was %08x %08x %08x %08x\n",
                                     pre[0], pre[1], pre[2], pre[3]);
                    }
                }
            }
            std::fflush(stderr);
        }

        ProbeState &probeState()
        {
            static ProbeState p;
            static bool initialized = false;
            if (!initialized)
            {
                initialized = true;
                const char *env = std::getenv("MSAE_VU1_HLE_DIFF");
                p.enabled = env != nullptr && env[0] != '\0' && env[0] != '0';
            }
            return p;
        }

        void probeDump(ProbeState &p, uint8_t *vu1Data)
        {
            while (p.dumped < p.taken)
            {
                const ProbeSample &m = p.samples[p.dumped];
                std::fprintf(stderr, "[vu1:hle:probe] sample=%u xtop=%u count=%u kickX=%u kickY=%u\n",
                             p.dumped, m.xtop, m.count, m.kickX, m.kickY);
                for (uint32_t r = 0; r < 4u; ++r)
                {
                    std::fprintf(stderr, "  vf%d = %.6f %.6f %.6f %.6f\n", r + 1,
                                 m.mvp[r][0], m.mvp[r][1], m.mvp[r][2], m.mvp[r][3]);
                }
                const char *names[5] = {"g28", "g55", "g56", "g57", "g58"};
                const float *vals[5] = {m.g28, m.g55, m.g56, m.g57, m.g58};
                for (uint32_t k = 0; k < 5u; ++k)
                {
                    std::fprintf(stderr, "  %s = %.6f %.6f %.6f %.6f\n", names[k],
                                 vals[k][0], vals[k][1], vals[k][2], vals[k][3]);
                }
                for (uint32_t g = 0; g < 8u; ++g)
                {
                    std::fprintf(stderr, "  g%d = %.6f %.6f %.6f %.6f\n", 80 + g,
                                 m.g80_87[g][0], m.g80_87[g][1], m.g80_87[g][2], m.g80_87[g][3]);
                }
                std::fprintf(stderr, "  input at xtop+2:\n");
                for (uint32_t q = 0; q < 6u; ++q)
                {
                    const uint32_t *w = reinterpret_cast<const uint32_t *>(m.input + q * 16u);
                    const float *f = reinterpret_cast<const float *>(m.input + q * 16u);
                    std::fprintf(stderr, "    +%u: %08x %08x %08x %08x  (%.5f %.5f %.5f %.5f)\n", q,
                                 w[0], w[1], w[2], w[3], f[0], f[1], f[2], f[3]);
                }
                {
                    const uint32_t tagOff = (m.kickX & 0x3FFu) * 16u;
                    uint32_t tw[4] = {0u, 0u, 0u, 0u};
                    if (tagOff + 16u <= PS2_VU1_DATA_SIZE)
                    {
                        std::memcpy(tw, vu1Data + tagOff, 16u);
                    }
                    const uint32_t nloop = tw[0] & 0x7FFFu;
                    const uint32_t nreg = (tw[1] >> 28) & 0xFu;
                    const uint32_t prim = (tw[1] >> 15) & 0x7FFu;
                    const uint32_t flg = (tw[1] >> 26) & 0x3u;
                    std::fprintf(stderr,
                                 "  tag: nloop=%u nreg=%u prim=%u flg=%u regs0=0x%x  (count_field=%u)\n",
                                 nloop, nreg, prim, flg, tw[2] & 0xFu, m.count);
                    for (uint32_t hq = 0; hq < 2u; ++hq)
                    {
                        const uint32_t off = (m.xtop + hq) * 16u;
                        uint32_t w4[4] = {0u, 0u, 0u, 0u};
                        if (off + 16u <= PS2_VU1_DATA_SIZE)
                        {
                            std::memcpy(w4, vu1Data + off, 16u);
                        }
                        std::fprintf(stderr, "  hdr xtop+%u: %08x %08x %08x %08x\n",
                                     hq, w4[0], w4[1], w4[2], w4[3]);
                    }
                }
                const uint32_t postX = readWord(vu1Data, 32u, 0u) & 0x3FFu;
                const uint32_t postY = readWord(vu1Data, 32u, 1u) & 0x3FFu;
                std::fprintf(stderr, "  ring pre  .x=%u .y=%u   post .x=%u .y=%u\n",
                             m.kickX, m.kickY, postX, postY);
                const char *ringName[2] = {"kickX", "kickY"};
                const uint8_t *pres[2] = {m.preX, m.preY};
                const uint32_t addrs[2] = {m.kickX, m.kickY};
                for (uint32_t which = 0; which < 2u; ++which)
                {
                    std::fprintf(stderr, "  %s=%u (pre -> post)\n", names[which], addrs[which]);
                    for (uint32_t q = 0; q < 4u; ++q)
                    {
                        const uint32_t off = (addrs[which] + q) * 16u;
                        if (off + 16u > PS2_VU1_DATA_SIZE)
                        {
                            break;
                        }
                        const uint32_t *post = reinterpret_cast<const uint32_t *>(vu1Data + off);
                        const uint32_t *pre = reinterpret_cast<const uint32_t *>(pres[which] + q * 16u);
                        std::fprintf(stderr,
                                     "    q%u pre %08x %08x %08x %08x | post %08x %08x %08x %08x%s\n",
                                     q, pre[0], pre[1], pre[2], pre[3],
                                     post[0], post[1], post[2], post[3],
                                     (pre[0] == post[0] && pre[1] == post[1] && pre[2] == post[2] &&
                                      pre[3] == post[3]) ? "  (same)" : "  (CHANGED)");
                    }
                }
                std::fflush(stderr);
                ++p.dumped;
            }
        }


        // 0x0480: out(cols 84..87) = M(cols 12..15) * M(cols 48..51), column-major.
        // Proven from the MULAx/MADDAy/MADDAz/MADDw chain at 0x04a8..0x0520, which
        // evaluates one output column per four FMACs and stores it with SQ.
        void replicate0480(const uint8_t *vu1Data, float out[4][4])
        {
            for (uint32_t col = 0; col < 4u; ++col)
            {
                const float rx = readFloat(vu1Data, 48u + col, 0u);
                const float ry = readFloat(vu1Data, 48u + col, 1u);
                const float rz = readFloat(vu1Data, 48u + col, 2u);
                const float rw = readFloat(vu1Data, 48u + col, 3u);
                for (uint32_t row = 0; row < 4u; ++row)
                {
                    // ACC = lhs[0]*rx + lhs[1]*ry + lhs[2]*rz + lhs[3]*rw
                    float acc = 0.0f;
                    for (uint32_t k = 0; k < 4u; ++k)
                    {
                        const float c = (k == 0u) ? rx : (k == 1u) ? ry : (k == 2u) ? rz : rw;
                        acc += readFloat(vu1Data, 12u + k, row) * c;
                    }
                    out[col][row] = acc;
                }
            }
        }

        void noteCounters(State &s)
        {
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration<double>(now - s.lastPrint).count() < 2.0)
            {
                return;
            }
            s.lastPrint = now;
            std::fprintf(stderr,
                         "[vu1:hle] mscal=%llu program=%llu fast=%llu cull=%llu culled_skipped=%llu "
                         "fb(mode=%llu clip=%llu bounds=%llu)\n",
                         static_cast<unsigned long long>(s.mscal),
                         static_cast<unsigned long long>(s.programMatch),
                         static_cast<unsigned long long>(s.fastPath),
                         static_cast<unsigned long long>(s.culled),
                         static_cast<unsigned long long>(s.culledSkipped),
                         static_cast<unsigned long long>(s.fallbackMode),
                         static_cast<unsigned long long>(s.fallbackClip),
                         static_cast<unsigned long long>(s.fallbackBounds));
            if (s.emptySeen != 0u)
            {
                std::fprintf(stderr,
                             "[vu1:hle:empty] seen=%llu model_match=%llu model_mismatch=%llu skipped=%llu "
                             "tag_changed=%llu tag_same=%llu concat_match=%llu concat_mismatch=%llu\n",
                             static_cast<unsigned long long>(s.emptySeen),
                             static_cast<unsigned long long>(s.emptyModelMatch),
                             static_cast<unsigned long long>(s.emptyModelMismatch),
                             static_cast<unsigned long long>(s.emptySkipped),
                             static_cast<unsigned long long>(s.emptyTagChanged),
                             static_cast<unsigned long long>(s.emptyTagSame),
                             static_cast<unsigned long long>(s.emptyConcatMatch),
                             static_cast<unsigned long long>(s.emptyConcatMismatch));
            }
            std::fflush(stderr);
            {
                std::vector<std::pair<uint64_t, uint32_t>> vt;
                vt.reserve(s.vi04Verts.size());
                for (const auto &entry : s.vi04Verts)
                {
                    vt.push_back({entry.second, entry.first});
                }
                std::sort(vt.rbegin(), vt.rend());
                if (vt.size() > 6u)
                {
                    vt.resize(6u);
                }
                std::fprintf(stderr, "[vu1:hle] vi04 by VERTICES:");
                for (const auto &entry : vt)
                {
                    std::fprintf(stderr, " 0x%04x=%llu", entry.second,
                                 static_cast<unsigned long long>(entry.first));
                }
                std::fprintf(stderr, "\n");
            }
            std::fprintf(stderr,
                         "[vu1:hle] nloop buckets [0,1,<=8,<=32,<=64,<=256,<=1024,>1024] = "
                         "%llu %llu %llu %llu %llu %llu %llu %llu  (large&prim4=%llu)\n",
                         static_cast<unsigned long long>(s.nloopBuckets[0]),
                         static_cast<unsigned long long>(s.nloopBuckets[1]),
                         static_cast<unsigned long long>(s.nloopBuckets[2]),
                         static_cast<unsigned long long>(s.nloopBuckets[3]),
                         static_cast<unsigned long long>(s.nloopBuckets[4]),
                         static_cast<unsigned long long>(s.nloopBuckets[5]),
                         static_cast<unsigned long long>(s.nloopBuckets[6]),
                         static_cast<unsigned long long>(s.nloopBuckets[7]),
                         static_cast<unsigned long long>(s.nloopLargePrimOk));
            if (s.nonStripSeen != 0u)
            {
                std::fprintf(stderr, "[vu1:hle] nonstrip seen=%llu skipped=%llu emitted_kicks=%llu\n",
                             static_cast<unsigned long long>(s.nonStripSeen),
                             static_cast<unsigned long long>(s.nonStripSkipped),
                             static_cast<unsigned long long>(s.nonStripWithKicks));
            }
            std::fprintf(stderr, "[vu1:hle] vi04 top:");
            {
                std::vector<std::pair<uint64_t, uint32_t>> sorted;
                sorted.reserve(s.vi04Histogram.size());
                for (const auto& entry : s.vi04Histogram)
                {
                    sorted.push_back({entry.second, entry.first});
                }
                std::sort(sorted.rbegin(), sorted.rend());
                if (sorted.size() > 6u)
                {
                    sorted.resize(6u);
                }
                for (const auto& entry : sorted)
                {
                    std::fprintf(stderr, " 0x%04x=%llu", entry.second,
                                 static_cast<unsigned long long>(entry.first));
                }
            }
            std::fprintf(stderr, " (distinct=%zu)\n", s.vi04Histogram.size());
        }
    }

    bool interceptMscal(PS2Runtime &runtime,
                        uint8_t *vu1Code,
                        uint8_t *vu1Data,
                        uint32_t startPC,
                        uint32_t top,
                        uint32_t itop)
    {
        (void)runtime;
        (void)itop;
        State &s = state();
        if (!s.enabled || startPC != kOverlayAEntry || vu1Code == nullptr || vu1Data == nullptr)
        {
            return false;
        }

        // Cache the code hash: it costs 16 KiB of hashing, and an overlay swap is
        // caught by the periodic re-check below rather than per call.
        if (!s.hashValid)
        {
            s.codeHash = fnv1a64(vu1Code, PS2_VU1_CODE_SIZE);
            s.hashValid = true;
            std::fprintf(stderr, "[vu1:hle] code hash = 0x%016llx (%s)\n",
                         static_cast<unsigned long long>(s.codeHash),
                         s.codeHash == kOverlayAHash ? "overlay A" : "UNKNOWN - JIT only");
            std::fflush(stderr);
        }

        std::lock_guard<std::mutex> lock(s.mutex);
        ++s.mscal;
        if (s.codeHash != kOverlayAHash)
        {
            noteCounters(s);
            return false;
        }
        ++s.programMatch;

        // vi04 as the guest actually reads it: ILW.z -> (56 * 16) + 8 = 0x388.
        const uint32_t vi04 = readWord(vu1Data, 56u, 2u) & 0xFFFFu;
        ++s.vi04Histogram[vi04];
        if (!isSupportedMode(static_cast<uint16_t>(vi04)))
        {
            // Any mode/setup bit at all: 0x0480 / 0x06a8 / 0x0000 / 0x0098 may need
            // to run (they write globals 84..87 and 57..59), so the JIT must execute.
            ++s.fallbackMode;
            noteCounters(s);
            return false;
        }

        const uint32_t count = vertexCountOf(vu1Data, top);
        // A staged tri-strip tag can never carry NLOOP > 1024 or a PRIM other than 4.
        // 39 % of dispatches do (Pass 2J), and they are the population that emits no
        // packet. Measure first (mode 2), skip later (mode 1).
        if ((count > 1024u) || (stagedPrimOf(vu1Data, top) != 0x004u))
        {
            ++s.nonStripSeen;
            if (s.skipNonStrip == 1)
            {
                ++s.nonStripSkipped;
                noteCounters(s);
                return true;
            }
            if (s.skipNonStrip == 2)
            {
                s.pendingNonStrip = true;
            }
            noteCounters(s);
            return false;
        }
        {
            const uint32_t bucket = count == 0u ? 0u : count <= 1u ? 1u : count <= 8u ? 2u
                                   : count <= 32u ? 3u : count <= 64u ? 4u : count <= 256u ? 5u
                                   : count <= 1024u ? 6u : 7u;
            ++s.nloopBuckets[bucket];
            if (count > 256u && stagedPrimOf(vu1Data, top) == 0x004u)
            {
                ++s.nloopLargePrimOk;
            }
        }
        s.vi04Verts[vi04] += count;
        if (count == 0u)
        {
            // An empty batch still runs 0x1c28 and 0x1f60, whose only observable
            // effects are: clip status 92(vi00) = 2 (bit2 modes force it at 0x1c58)
            // and the 32(vi00) double-buffer pointer swap done by 0x1f60.
            // Predict them, then either verify against the JIT (default) or apply
            // them and skip VU1 (MSAE_VU1_HLE_EMPTY=1).
            ++s.emptySeen;
            const uint32_t ringBefore = readWord(vu1Data, 32u, 0u) & 0x3FFu;
            const uint32_t ringPair = readWord(vu1Data, 32u, 1u) & 0x3FFu;
            if (s.emptySkipEnabled)
            {
                writeWord(vu1Data, 32u, 0u, ringPair);
                writeWord(vu1Data, 32u, 1u, ringBefore);
                writeWord(vu1Data, 92u, 0u, 2u);
                ++s.emptySkipped;
                noteCounters(s);
                return true;
            }
            // Verification mode: remember the prediction so the post-run hook can
            // compare it against what the JIT actually left behind.
            s.emptyPending = true;
            s.emptyPendingX = ringPair;   // expected .x after the swap
            s.emptyPendingY = ringBefore; // expected .y after the swap
            s.emptyPendingStatus = 2u;
            {
                // The GIFtag at the ring block is written by 0x09a0's epilogue, so a
                // changed tag proves the body was entered even when count == 0.
                uint64_t tag = 0u;
                const uint32_t tagOffset = ringBefore * 16u;
                if (tagOffset + 8u <= PS2_VU1_DATA_SIZE)
                {
                    std::memcpy(&tag, vu1Data + tagOffset, sizeof(tag));
                }
                s.emptyPendingTag = tag;
                // 0x1b40 always reaches `B 0x0480` before the body, so even a batch
                // that terminates inside the loader has rewritten globals 84..87.
                replicate0480(vu1Data, s.emptyPendingConcat);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    for (uint32_t lane = 0; lane < 4u; ++lane)
                    {
                        s.emptyPendingGlobals[c][lane] = readFloat(vu1Data, 84u + c, lane);
                    }
                }
            }
            noteCounters(s);
            return false;
        }
        if (count > 256u || top + 128u + count > 1024u)
        {
            ++s.fallbackBounds;
            noteCounters(s);
            return false;
        }

        const uint32_t kick = kickQword(vu1Data);
        if (gifPrim(vu1Data, kick) != 0x004u)
        {
            // Not a triangle strip: only PRIM 0x004 is in scope for the fast path.
            ++s.fallbackClip;
            noteCounters(s);
            return false;
        }

        // Evaluate the cull against the *current* chunk, never the stale status word.
        const ClipProbe probe = probeChunkClip(vu1Data, top);
        if (!probe.valid)
        {
            ++s.fallbackBounds;
            noteCounters(s);
            return false;
        }
        if (probe.status == 1u)
        {
            ++s.culled;
            if (s.cullEnabled)
            {
                // Mirror 0x0870's only externally visible side effect so the next
                // program sees the same state it would have seen with the JIT.
                writeWord(vu1Data, 92u, 0u, 1u);
                ++s.culledSkipped;
                noteCounters(s);
                return true; // caller skips m_vu1.execute
            }
            noteCounters(s);
            return false;
        }

        ++s.fastPath;
        captureKernelSample(runtime, vu1Data, top, count, vi04);
        noteCounters(s);

        ProbeState &p = probeState();
        if (p.enabled && p.taken < 3u && count >= 3u)
        {
            ProbeSample &m = p.samples[p.taken];
            m = ProbeSample{};
            m.xtop = top;
            m.count = count;
            m.kickX = readWord(vu1Data, 32u, 0u) & 0x3FFu;
            m.kickY = readWord(vu1Data, 32u, 1u) & 0x3FFu;
            const VU1State &vu = runtime.vu1().state();
            for (uint32_t r = 0; r < 4u; ++r)
            {
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    m.mvp[r][lane] = vu.vf[r + 1u][lane];
                }
            }
            for (uint32_t lane = 0; lane < 4u; ++lane)
            {
                m.g28[lane] = readFloat(vu1Data, 28u, lane);
                m.g55[lane] = readFloat(vu1Data, 55u, lane);
                m.g56[lane] = readFloat(vu1Data, 56u, lane);
                m.g57[lane] = readFloat(vu1Data, 57u, lane);
                m.g58[lane] = readFloat(vu1Data, 58u, lane);
            }
            for (uint32_t g = 0; g < 8u; ++g)
            {
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    m.g80_87[g][lane] = readFloat(vu1Data, 80u + g, lane);
                }
            }
            {
                const uint32_t offX = (m.kickX & 0x3FFu) * 16u;
                const uint32_t offY = (m.kickY & 0x3FFu) * 16u;
                if (offX + sizeof(m.preX) <= PS2_VU1_DATA_SIZE)
                {
                    std::memcpy(m.preX, vu1Data + offX, sizeof(m.preX));
                }
                if (offY + sizeof(m.preY) <= PS2_VU1_DATA_SIZE)
                {
                    std::memcpy(m.preY, vu1Data + offY, sizeof(m.preY));
                }
            }
            const uint32_t base = (top + 2u) * 16u;
            if (base + sizeof(m.input) <= PS2_VU1_DATA_SIZE)
            {
                std::memcpy(m.input, vu1Data + base, sizeof(m.input));
            }
            ++p.taken;
        }
        // Vertex HLE is not wired yet: fall through to the JIT so the frame is
        // always correct. Counted above so the coverage is measurable.
        return false;
    }

    void afterVu1Execute(uint8_t *vu1Data)
    {
        {
            KernState &k = kernState();
            if (k.enabled && k.pending && vu1Data != nullptr && k.dumps < 4u)
            {
                k.pending = false;
                ++k.dumps;
                dumpKernelSample(vu1Data);
            }
        }
        {
            State &st = state();
            if (st.enabled && st.pendingNonStrip)
            {
                st.pendingNonStrip = false;
                if (MSAE_vu1LastRunKicks() != 0u)
                {
                    ++st.nonStripWithKicks;
                }
            }
        }
        {
            State &st = state();
            if (st.enabled && st.emptyPending && vu1Data != nullptr)
            {
                st.emptyPending = false;
                const uint32_t gotX = readWord(vu1Data, 32u, 0u) & 0x3FFu;
                const uint32_t gotY = readWord(vu1Data, 32u, 1u) & 0x3FFu;
                const uint32_t gotStatus = readWord(vu1Data, 92u, 0u);
                {
                    uint64_t tagAfter = 0u;
                    const uint32_t tagOffset = gotX * 16u;
                    if (tagOffset + 8u <= PS2_VU1_DATA_SIZE)
                    {
                        std::memcpy(&tagAfter, vu1Data + tagOffset, sizeof(tagAfter));
                    }
                    if (tagAfter != st.emptyPendingTag)
                    {
                        ++st.emptyTagChanged;
                    }
                    else
                    {
                        ++st.emptyTagSame;
                    }
                }
                {
                    bool concatOk = true;
                    for (uint32_t c = 0; c < 4u && concatOk; ++c)
                    {
                        for (uint32_t lane = 0; lane < 4u; ++lane)
                        {
                            const float now = readFloat(vu1Data, 84u + c, lane);
                            const float want = st.emptyPendingConcat[c][lane];
                            const float before = st.emptyPendingGlobals[c][lane];
                            if (now == before)
                            {
                                continue; // this product did not touch 84..87 here
                            }
                            const float diff = now > want ? now - want : want - now;
                            const float tol = 1.0e-4f * (want > 0.0f ? want : -want) + 1.0e-6f;
                            if (diff > tol)
                            {
                                concatOk = false;
                                break;
                            }
                        }
                    }
                    if (concatOk)
                    {
                        ++st.emptyConcatMatch;
                    }
                    else
                    {
                        ++st.emptyConcatMismatch;
                    }
                }
                if (gotX == st.emptyPendingX && gotY == st.emptyPendingY &&
                    gotStatus == st.emptyPendingStatus)
                {
                    ++st.emptyModelMatch;
                }
                else
                {
                    ++st.emptyModelMismatch;
                    if (st.emptyModelMismatch <= 5u)
                    {
                        std::fprintf(stderr,
                                     "[vu1:hle:empty] model mismatch: ringX %u!=%u ringY %u!=%u "
                                     "status %u!=%u\n",
                                     gotX, st.emptyPendingX, gotY, st.emptyPendingY,
                                     gotStatus, st.emptyPendingStatus);
                        std::fflush(stderr);
                    }
                }
            }
        }
        ProbeState &p = probeState();
        if (!p.enabled || vu1Data == nullptr || p.dumped >= p.taken)
        {
            return;
        }
        probeDump(p, vu1Data);
    }

    void logCounters()
    {
        State &s = state();
        if (!s.enabled)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(s.mutex);
        std::fprintf(stderr,
                     "[vu1:hle] final mscal=%llu program=%llu fast=%llu cull=%llu culled_skipped=%llu "
                     "fb(mode=%llu clip=%llu bounds=%llu)\n",
                     static_cast<unsigned long long>(s.mscal),
                     static_cast<unsigned long long>(s.programMatch),
                     static_cast<unsigned long long>(s.fastPath),
                     static_cast<unsigned long long>(s.culled),
                     static_cast<unsigned long long>(s.culledSkipped),
                     static_cast<unsigned long long>(s.fallbackMode),
                     static_cast<unsigned long long>(s.fallbackClip),
                     static_cast<unsigned long long>(s.fallbackBounds));
        std::fflush(stderr);
    }

    namespace
    {
        inline float bitsToF32(uint32_t b)
        {
            float f;
            std::memcpy(&f, &b, sizeof(f));
            return f;
        }

        inline uint32_t f32ToBits(float f)
        {
            uint32_t b;
            std::memcpy(&b, &f, sizeof(b));
            return b;
        }

        inline int32_t s16(uint32_t v)
        {
            return static_cast<int32_t>(static_cast<int16_t>(v & 0xFFFFu));
        }

        inline uint16_t readU16(const uint8_t *vuData, uint32_t qword, uint32_t lane)
        {
            const uint32_t off = (qword & 0x3FFu) * 16u + (lane & 3u) * 4u;
            uint16_t v = 0u;
            std::memcpy(&v, vuData + off, sizeof(v));
            return v;
        }

        inline void writeU16(uint8_t *vuData, uint32_t qword, uint32_t lane, uint16_t val)
        {
            // Match JIT ISW (movStore16BaseR12): upper 16 bits of the 32-bit word survive.
            const uint32_t off = (qword & 0x3FFu) * 16u + (lane & 3u) * 4u;
            std::memcpy(vuData + off, &val, sizeof(val));
        }

        inline __m128 loadQ(const uint8_t *vuData, uint32_t qword)
        {
            return _mm_loadu_ps(reinterpret_cast<const float *>(vuData + (qword & 0x3FFu) * 16u));
        }

        inline void storeQ(uint8_t *vuData, uint32_t qword, __m128 v)
        {
            _mm_storeu_ps(reinterpret_cast<float *>(vuData + (qword & 0x3FFu) * 16u), v);
        }

        inline __m128 moveXY(__m128 dst, __m128 src)
        {
            return _mm_castpd_ps(_mm_move_sd(_mm_castps_pd(dst), _mm_castps_pd(src)));
        }

        inline __m128 clampFltMax(__m128 v)
        {
            const __m128 hi = _mm_castsi128_ps(_mm_set1_epi32(0x7F7FFFFFu));
            const __m128 lo = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0xFF7FFFFFu)));
            return _mm_max_ps(_mm_min_ps(v, hi), lo);
        }

        // Exact JIT CLIPw.xyz semantics (raw register bits, no fastNorm).
        inline void clipStep(uint32_t &clip, __m128 vec, float wRaw)
        {
            uint32_t wBits = f32ToBits(wRaw);
            const uint32_t exp = wBits & 0x7F800000u;
            const int32_t limit = static_cast<int32_t>((exp != 0u) ? (wBits & 0x7FFFFFFFu) : 0x007FFFFFu);

            alignas(16) uint32_t raw[4];
            _mm_store_ps(reinterpret_cast<float *>(raw), vec);

            uint32_t flags = 0u;
            for (int c = 0; c < 3; ++c)
            {
                const uint32_t a = raw[c];
                if (static_cast<int32_t>(a) > limit)
                    flags |= (1u << (c * 2));
                if (static_cast<int32_t>(a ^ 0x80000000u) > limit)
                    flags |= (1u << (c * 2 + 1));
            }
            clip = ((clip << 6u) | flags) & 0xFFFFFFu;
        }

        inline __m128 mat4Mul3PlusW(__m128 c0, __m128 c1, __m128 c2, __m128 c3, __m128 v)
        {
            const __m128 vx = clampFltMax(_mm_shuffle_ps(v, v, 0x00));
            const __m128 vy = clampFltMax(_mm_shuffle_ps(v, v, 0x55));
            const __m128 vz = clampFltMax(_mm_shuffle_ps(v, v, 0xAA));
            __m128 acc = _mm_mul_ps(clampFltMax(c0), vx);
            acc = _mm_add_ps(_mm_mul_ps(clampFltMax(c1), vy), acc);
            acc = _mm_add_ps(_mm_mul_ps(clampFltMax(c2), vz), acc);
            return _mm_add_ps(_mm_mul_ps(clampFltMax(c3), _mm_set1_ps(1.0f)), acc);
        }

        inline __m128 mat4Mul4(__m128 c0, __m128 c1, __m128 c2, __m128 c3, __m128 v)
        {
            const __m128 vx = clampFltMax(_mm_shuffle_ps(v, v, 0x00));
            const __m128 vy = clampFltMax(_mm_shuffle_ps(v, v, 0x55));
            const __m128 vz = clampFltMax(_mm_shuffle_ps(v, v, 0xAA));
            const __m128 vw = clampFltMax(_mm_shuffle_ps(v, v, 0xFF));
            __m128 acc = _mm_mul_ps(clampFltMax(c0), vx);
            acc = _mm_add_ps(_mm_mul_ps(clampFltMax(c1), vy), acc);
            acc = _mm_add_ps(_mm_mul_ps(clampFltMax(c2), vz), acc);
            return _mm_add_ps(_mm_mul_ps(clampFltMax(c3), vw), acc);
        }

        constexpr uint32_t kOverlayACodeBytes = 0x1FB0u;
        constexpr uint64_t kOverlayAPrefixHash = 0x70858bd5ba50998dull;

        inline bool isOverlayACode(const Vu1HleLegContext &ctx)
        {
            if (ctx.codeSize < kOverlayACodeBytes || ctx.vuCode == nullptr)
                return false;
            thread_local uint64_t t_lastGen = ~0ull;
            thread_local const uint8_t *t_lastCode = nullptr;
            thread_local bool t_isOverlayA = false;
            if (ctx.codeGeneration != t_lastGen || ctx.vuCode != t_lastCode || ctx.codeGeneration == 0ull)
            {
                t_lastGen = ctx.codeGeneration;
                t_lastCode = ctx.vuCode;
                t_isOverlayA = (fnv1a64(ctx.vuCode, kOverlayACodeBytes) == kOverlayAPrefixHash);
            }
            return t_isOverlayA;
        }

        bool runBodyLeg1c28(Vu1HleLegContext &ctx)
        {
            PS2_TRACY_ZONE_N("vu1_hle_0x1c28");
            VU1State *st = ctx.state;
            uint8_t *vuData = ctx.vuData;

            const int32_t vi04 = s16(static_cast<uint32_t>(st->vi[4]));
            const int32_t vi05Entry = s16(static_cast<uint32_t>(st->vi[5]));
            const uint32_t top = st->top & 0x3FFu;
            const int32_t vi07Raw = s16(readU16(vuData, top + 1u, 0u));
            const uint32_t count = static_cast<uint32_t>(vi07Raw) & 0x7FFFu;

            // Keep count==0 or >256 on JIT for now (rare / never occurs in fast path).
            if (count == 0u || count > 256u)
                return false;

            // Load live state into locals (committed at end or on 0x0e60 handoff).
            __m128 vf[32];
            for (uint32_t r = 0u; r < 32u; ++r)
                vf[r] = _mm_loadu_ps(st->vf[r]);
            __m128 acc = _mm_loadu_ps(st->acc);
            float qReg = st->q;
            float iReg = st->i;
            uint32_t clip = st->clip;

            int32_t vi[16];
            for (uint32_t r = 0u; r < 16u; ++r)
                vi[r] = s16(static_cast<uint32_t>(st->vi[r]));
            vi[0] = 0;
            vi[6] = static_cast<int32_t>(top);
            vi[7] = vi07Raw;

            // ---- 0x1c28..0x1c90: control + optional 0x0870 cull ----
            if ((vi04 & 4) != 0)
            {
                vi[2] = 2;
                writeU16(vuData, 92u, 0u, 2u);
                vi[3] = 0x7FFF;
                vi[7] = vi07Raw & 0x7FFF;
            }
            else
            {
                // 0x1c70 BAL 0x0870; delay: LQ.xyzw vf09, 0(vi06)
                vi[15] = 0x1c80 / 8;
                vf[9] = loadQ(vuData, top);

                vf[5] = loadQ(vuData, 88u);
                vf[6] = loadQ(vuData, 89u);
                vf[7] = loadQ(vuData, 90u);
                vf[8] = loadQ(vuData, 91u);
                vf[11] = loadQ(vuData, 22u);
                vf[12] = loadQ(vuData, 23u);
                vf[13] = loadQ(vuData, 24u);
                vf[19] = loadQ(vuData, 28u);
                vf[14] = loadQ(vuData, 25u);
                vf[15] = loadQ(vuData, 26u);
                vf[16] = loadQ(vuData, 27u);

                // vf10 = M(88..91) * (vf09.xyz, 1.0f)
                vf[10] = mat4Mul3PlusW(vf[5], vf[6], vf[7], vf[8], vf[9]);

                // 0x08c8 ADD.xy vf20, vf19, vf10.z
                {
                    const __m128 z10 = _mm_shuffle_ps(vf[10], vf[10], 0xAA);
                    const __m128 sum = _mm_add_ps(vf[19], z10);
                    // mask .xy (low 2 floats)
                    vf[20] = moveXY(vf[20], sum);
                }

                // 0x08d0..0x08e0 vf17 = M(22..24) * vf10.xyz
                {
                    const __m128 vx = clampFltMax(_mm_shuffle_ps(vf[10], vf[10], 0x00));
                    const __m128 vy = clampFltMax(_mm_shuffle_ps(vf[10], vf[10], 0x55));
                    const __m128 vz = clampFltMax(_mm_shuffle_ps(vf[10], vf[10], 0xAA));
                    __m128 a = _mm_mul_ps(clampFltMax(vf[11]), vx);
                    a = _mm_add_ps(_mm_mul_ps(clampFltMax(vf[12]), vy), a);
                    vf[17] = _mm_add_ps(_mm_mul_ps(clampFltMax(vf[13]), vz), a);
                }
                // 0x08e8..0x08f8 vf18 = M(25..27) * vf10.xyz
                {
                    const __m128 vx = clampFltMax(_mm_shuffle_ps(vf[10], vf[10], 0x00));
                    const __m128 vy = clampFltMax(_mm_shuffle_ps(vf[10], vf[10], 0x55));
                    const __m128 vz = clampFltMax(_mm_shuffle_ps(vf[10], vf[10], 0xAA));
                    __m128 a = _mm_mul_ps(clampFltMax(vf[14]), vx);
                    a = _mm_add_ps(_mm_mul_ps(clampFltMax(vf[15]), vy), a);
                    acc = _mm_add_ps(_mm_mul_ps(clampFltMax(vf[16]), vz), a);
                    vf[18] = acc;
                }
                // 0x0900 ADD.xy vf19, vf19, vf10.z | MR32.z vf20, vf17
                {
                    const __m128 z10 = _mm_shuffle_ps(vf[10], vf[10], 0xAA);
                    const __m128 sum = _mm_add_ps(vf[19], z10);
                    vf[19] = moveXY(vf[19], sum);

                    alignas(16) float f17[4], f20[4];
                    _mm_store_ps(f17, vf[17]);
                    _mm_store_ps(f20, vf[20]);
                    f20[2] = f17[3];
                    vf[20] = _mm_load_ps(f20);
                }
                // 0x0918 MR32.z vf19, vf18
                {
                    alignas(16) float f18[4], f19[4];
                    _mm_store_ps(f18, vf[18]);
                    _mm_store_ps(f19, vf[19]);
                    f19[2] = f18[3];
                    vf[19] = _mm_load_ps(f19);
                }

                alignas(16) float f9[4];
                _mm_store_ps(f9, vf[9]);
                clipStep(clip, vf[17], f9[3]);
                clipStep(clip, vf[20], f9[3]);
                clipStep(clip, vf[18], f9[3]);
                clipStep(clip, vf[19], f9[3]);

                if ((clip & 0xAA9000u) != 0u)
                {
                    vi[1] = 1;
                    vi[2] = 1;
                }
                else
                {
                    vi[1] = ((clip | 0xFFFAA9u) == 0xFFFFFFu) ? 1 : 0;
                    vi[2] = (vi[1] != 0) ? 0 : 2;
                }
                writeU16(vuData, 92u, 0u, static_cast<uint16_t>(vi[2]));

                // 0x1c80 IBEQ vi05, vi02, 0x1d20; delay: IADDIU vi03, vi00, -1
                vi[3] = 0x7FFF;
                if (vi05Entry == vi[2])
                {
                    // Culled -> 0x1d20 B 0x1c18; delay: ILW.z vi04, 56(vi00); 0x1c18 vi05=1, E-bit
                    vi[4] = s16(readU16(vuData, 56u, 2u));
                    vi[5] = 1;
                    for (uint32_t r = 1u; r < 32u; ++r)
                        _mm_storeu_ps(st->vf[r], vf[r]);
                    for (uint32_t r = 1u; r < 16u; ++r)
                        st->vi[r] = vi[r];
                    _mm_storeu_ps(st->acc, acc);
                    st->clip = clip;
                    st->pc = 0x1c28u;
                    ctx.cyclesExecuted = 55ull;
                    return true;
                }
                vi[7] = vi07Raw & 0x7FFF;
            }

            // ---- 0x1c90..0x1cc8: Path A vs Path B ----
            vi[1] = 16;
            vi[2] = vi04 & 16;
            vi[15] = 921; // 0x1cc8 / 8

            const __m128 scaleItof12 = _mm_set1_ps(1.0f / 4096.0f);
            const __m128 g55 = loadQ(vuData, 55u);
            iReg = 0.0078125f;
            vf[18] = _mm_move_ss(g55, g55);
            // MULi.w vf18, vf18, I (only .w lane)
            {
                alignas(16) float f55[4];
                _mm_store_ps(f55, g55);
                f55[3] = f55[3] * iReg;
                vf[18] = _mm_load_ps(f55);
            }
            const __m128 alphaScaleW = _mm_shuffle_ps(vf[18], vf[18], 0xFF);

            // Alpha loop (identical in 0x1d48..0x1db0 and 0x1e68..0x1ed0)
            const __m128i wLaneMask = _mm_set_epi32(-1, 0, 0, 0);
            __m128 lastAlphaOut = _mm_setzero_ps();
            const bool fastSimd = !kernelHleDiffEnabled();
            uint32_t alphaK = 0u;
#if defined(__AVX2__)
            if (fastSimd && (top + 66u + count) <= 0x400u && count >= 3u)
            {
                const __m256 alphaScaleW256 = _mm256_set_m128(alphaScaleW, alphaScaleW);
                for (; alphaK + 2u < count; alphaK += 2u)
                {
                    float *ptr = reinterpret_cast<float *>(vuData + (top + 66u + alphaK) * 16u);
                    const __m256 raw = _mm256_loadu_ps(ptr);
                    const __m256 flt = _mm256_cvtepi32_ps(_mm256_castps_si256(raw));
                    const __m256i outI = _mm256_cvttps_epi32(_mm256_mul_ps(flt, alphaScaleW256));
                    const __m256i blended = _mm256_blend_epi32(_mm256_castps_si256(raw), outI, 0x88);
                    _mm256_storeu_si256(reinterpret_cast<__m256i *>(ptr), blended);
                }
            }
#endif
            for (; alphaK < count; ++alphaK)
            {
                const uint32_t q = (top + 66u + alphaK) & 0x3FFu;
                const __m128 raw = loadQ(vuData, q);
                const __m128 flt = _mm_cvtepi32_ps(_mm_castps_si128(raw));
                const __m128 mul = _mm_mul_ps(flt, alphaScaleW);
                const __m128i outI = _mm_cvttps_epi32(mul);
                lastAlphaOut = _mm_castsi128_ps(
                    _mm_or_si128(_mm_and_si128(outI, wLaneMask),
                                 _mm_andnot_si128(wLaneMask, _mm_castps_si128(raw))));
                storeQ(vuData, q, lastAlphaOut);
            }
            vf[11] = lastAlphaOut;
            // After alpha loop: vf09 = mem[top+66+count-1] (or next preloaded), vf07 = mem[top+66+count+1]
            // (We load vf[9] explicitly if Path A needs iter-0 stale vf09.)

            if (vi[2] == 0)
            {
                // ---- Path A (0x1db8..0x1e40) ----
                const __m128 g57 = loadQ(vuData, 57u);
                const __m128 g58 = loadQ(vuData, 58u);
                const __m128 imm16 = _mm_set1_ps(16.0f);
                const __m128i xyzMask = _mm_set_epi32(0, -1, -1, -1);
                iReg = 16.0f;
                __m128 curVf11 = vf[11];
                __m128 lastVf10 = _mm_setzero_ps();

                uint32_t k = 0u;
#if defined(__AVX2__)
                if (fastSimd && (top + 130u + count) <= 0x400u && count >= 3u)
                {
                    const __m256 scalePos256 = _mm256_set1_ps(16.0f / 4096.0f);
                    const __m256 scaleItof12_256 = _mm256_set1_ps(1.0f / 4096.0f);
                    const __m256 g57Plus58_256 = _mm256_set_m128(_mm_add_ps(g57, g58), _mm_add_ps(g57, g58));
                    const __m256 curZw256 = _mm256_set_m128(curVf11, curVf11);
                    for (; k + 2u < count; k += 2u)
                    {
                        float *posPtr = reinterpret_cast<float *>(vuData + (top + 2u + k) * 16u);
                        const __m256 rawPos = _mm256_loadu_ps(posPtr);
                        const __m256 posScaled = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_castps_si256(rawPos)), scalePos256);
                        _mm256_storeu_ps(posPtr, _mm256_blend_ps(rawPos, posScaled, 0x77));

                        float *uvPtr = reinterpret_cast<float *>(vuData + (top + 130u + k) * 16u);
                        const __m256 rawUv = _mm256_loadu_ps(uvPtr);
                        const __m256 uvF = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_castps_si256(rawUv)), scaleItof12_256);
                        const __m256 uvXY = _mm256_mul_ps(uvF, g57Plus58_256);
                        _mm256_storeu_ps(uvPtr, _mm256_blend_ps(curZw256, uvXY, 0x33));
                    }
                }
#endif
                for (; k < count; ++k)
                {
                    const uint32_t posQ = (top + 2u + k) & 0x3FFu;
                    const __m128 rawPos = loadQ(vuData, posQ);
                    const __m128 posScaled = _mm_mul_ps(
                        _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(rawPos)), scaleItof12),
                        imm16);
                    lastVf10 = posScaled;
                    storeQ(vuData, posQ, _mm_castsi128_ps(_mm_or_si128(
                        _mm_and_si128(_mm_castps_si128(posScaled), xyzMask),
                        _mm_andnot_si128(xyzMask, _mm_castps_si128(rawPos)))));

                    const uint32_t uvQ = (top + 130u + k) & 0x3FFu;
                    const __m128 rawUv = loadQ(vuData, uvQ);
                    const __m128 uvF = _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(rawUv)), scaleItof12);
                    const __m128 uvXY = _mm_add_ps(_mm_mul_ps(uvF, g58), _mm_mul_ps(uvF, g57));
                    curVf11 = moveXY(curVf11, uvXY);
                    storeQ(vuData, uvQ, curVf11);
                }
                vf[10] = lastVf10;
                vf[11] = curVf11;
                vf[17] = g57;
                vf[18] = g58;
            }
            else
            {
                // ---- Path B (0x1e50..0x1f50) ----
                const __m128 g57 = loadQ(vuData, 57u);
                const __m128 g58 = loadQ(vuData, 58u);
                __m128 curVf11 = vf[11]; // .zw from last alpha vertex survives
                uint32_t k = 0u;
#if defined(__AVX2__)
                if (fastSimd && (top + 130u + count) <= 0x400u && count >= 3u)
                {
                    const __m256 scaleItof12_256 = _mm256_set1_ps(1.0f / 4096.0f);
                    const __m256 g57Plus58_256 = _mm256_set_m128(_mm_add_ps(g57, g58), _mm_add_ps(g57, g58));
                    const __m256 curZw256 = _mm256_set_m128(curVf11, curVf11);
                    for (; k + 2u < count; k += 2u)
                    {
                        float *uvPtr = reinterpret_cast<float *>(vuData + (top + 130u + k) * 16u);
                        const __m256 rawUv = _mm256_loadu_ps(uvPtr);
                        const __m256 uvF = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_castps_si256(rawUv)), scaleItof12_256);
                        const __m256 uvXY = _mm256_mul_ps(uvF, g57Plus58_256);
                        _mm256_storeu_ps(uvPtr, _mm256_blend_ps(curZw256, uvXY, 0x33));
                    }
                }
#endif
                for (; k < count; ++k)
                {
                    const uint32_t uq = (top + 130u + k) & 0x3FFu;
                    const __m128 rawUv = loadQ(vuData, uq);
                    const __m128 uvF = _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(rawUv)), scaleItof12);
                    const __m128 res = _mm_add_ps(_mm_mul_ps(uvF, g58), _mm_mul_ps(uvF, g57));
                    curVf11 = moveXY(curVf11, res);
                    storeQ(vuData, uq, curVf11);
                }
                vf[10] = _mm_setzero_ps();
                vf[11] = curVf11;
                vf[17] = g57;
                vf[18] = g58;
            }

            // ---- 0x1cc8 BAL 0x09a0: position + fog + GS ring pack (or Direct VBO pack) ----
            const uint32_t ringA = readU16(vuData, 32u, 0u) & 0x3FFu;
            const __m128 c0 = clampFltMax(vf[1]);
            const __m128 c1 = clampFltMax(vf[2]);
            const __m128 c2 = clampFltMax(vf[3]);
            const __m128 c3 = clampFltMax(vf[4]);
            const __m128 g28 = loadQ(vuData, 28u);
            const __m128 g56 = loadQ(vuData, 56u);
            const __m128 immFtoi4 = _mm_set1_ps(16.0f);
            const __m128 immFtoi12 = _mm_set1_ps(4096.0f);
            const __m128 fogMax = _mm_set1_ps(0.99609375f); // 0x3f7f0000
            const __m128 zero = _mm_setzero_ps();
            const __m128 ones = _mm_set1_ps(1.0f);
            const __m128i xyzLaneMask = _mm_set_epi32(0, -1, -1, -1);

            const __m128 g28z = _mm_shuffle_ps(g28, g28, 0xAA);
            const __m128 g28w = _mm_shuffle_ps(g28, g28, 0xFF);

            // Preserve vf11.w with fastNorm (MULq normalizes denormals to +-0.0f) for STQ.w
            float vf11W = _mm_cvtss_f32(_mm_shuffle_ps(vf[11], vf[11], 0xFF));
            {
                const uint32_t b = f32ToBits(vf11W);
                const uint32_t exp = b & 0x7F800000u;
                if (exp == 0u)
                    vf11W = bitsToF32(b & 0x80000000u);
                else if (exp == 0x7F800000u)
                    vf11W = bitsToF32((b & 0x80000000u) | 0x7F7FFFFFu);
            }
            const __m128 stZAndW = _mm_set_ps(vf11W, 1.0f, 0.0f, 0.0f);

            constexpr uint32_t kMaxDirectVerts = 64u;
            msae_gs::DirectTriStripHeader directHdr{};
            msae_gs::DirectStripVertex directVerts[kMaxDirectVerts];
            msae_gs::GpuVu1ChunkHeader gpuHdr{};
            msae_gs::GpuVu1RawVertex gpuVerts[kMaxDirectVerts];
            uint32_t directAdcWords[kMaxDirectVerts];
            bool directMode = false;
            bool gpuMode = false;
            if (ctx.directTriStrip != nullptr && count >= 3u && count <= kMaxDirectVerts)
            {
                const uint32_t tagOff = ((top + 1u) & 0x3FFu) * 16u;
                uint64_t tagLo = 0ull, tagHi = 0ull;
                std::memcpy(&tagLo, vuData + tagOff, 8u);
                std::memcpy(&tagHi, vuData + tagOff + 8u, 8u);
                const uint32_t tagNloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
                const bool tagEop = ((tagLo >> 15u) & 1u) != 0u;
                const bool tagPre = ((tagLo >> 46u) & 1u) != 0u;
                const uint16_t tagPrim = static_cast<uint16_t>((tagLo >> 47u) & 0x7FFu);
                const uint32_t tagFlg = static_cast<uint32_t>((tagLo >> 58u) & 0x3u);
                const uint32_t tagNreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
                const uint32_t r0 = static_cast<uint32_t>(tagHi & 0xFu);
                const uint32_t r1 = static_cast<uint32_t>((tagHi >> 4u) & 0xFu);
                const uint32_t r2 = static_cast<uint32_t>((tagHi >> 8u) & 0xFu);
                const uint32_t primType = tagPrim & 0x7u;
                const bool primOk = !tagPre || (primType == 3u || primType == 4u || primType == 5u);
                if (tagNloop == count && tagEop && tagFlg == 0u && tagNreg == 3u &&
                    r0 == 0x02u && r1 == 0x01u && (r2 == 0x04u || r2 == 0x05u) && primOk)
                {
                    directMode = true;
                    directHdr.vertexCount = count;
                    directHdr.primReg = tagPrim;
                    directHdr.pre = tagPre ? 1u : 0u;
                    directHdr.isXyzf2 = (r2 == 0x04u) ? 1u : 0u;
                }
            }

            auto transformAndPack = [&](bool writeToVuData, bool useOverrideAdc)
            {
                int32_t lastAdc = 0;
                int32_t lastPw = 0;
                uint32_t k = 0u;
                if (fastSimd && !writeToVuData && !useOverrideAdc && (top + 130u + count) <= 0x400u && count >= 9u)
                {
                    alignas(16) float c0a[4], c1a[4], c2a[4], c3a[4], g56a[4], g28a[4];
                    _mm_store_ps(c0a, c0);
                    _mm_store_ps(c1a, c1);
                    _mm_store_ps(c2a, c2);
                    _mm_store_ps(c3a, c3);
                    _mm_store_ps(g56a, g56);
                    _mm_store_ps(g28a, g28);
                    const __m128 fltHi4 = _mm_castsi128_ps(_mm_set1_epi32(0x7F7FFFFFu));
                    const __m128 fltLo4 = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0xFF7FFFFFu)));
#if defined(__AVX2__)
                    const __m256 c0x = _mm256_set1_ps(c0a[0]), c0y = _mm256_set1_ps(c0a[1]), c0z = _mm256_set1_ps(c0a[2]), c0w = _mm256_set1_ps(c0a[3]);
                    const __m256 c1x = _mm256_set1_ps(c1a[0]), c1y = _mm256_set1_ps(c1a[1]), c1z = _mm256_set1_ps(c1a[2]), c1w = _mm256_set1_ps(c1a[3]);
                    const __m256 c2x = _mm256_set1_ps(c2a[0]), c2y = _mm256_set1_ps(c2a[1]), c2z = _mm256_set1_ps(c2a[2]), c2w = _mm256_set1_ps(c2a[3]);
                    const __m256 c3x = _mm256_set1_ps(c3a[0]), c3y = _mm256_set1_ps(c3a[1]), c3z = _mm256_set1_ps(c3a[2]), c3w = _mm256_set1_ps(c3a[3]);
                    const __m256 fltHi8 = _mm256_set_m128(fltHi4, fltHi4);
                    const __m256 fltLo8 = _mm256_set_m128(fltLo4, fltLo4);
                    const __m256 ones8 = _mm256_set1_ps(1.0f);
                    const __m256 zero8 = _mm256_setzero_ps();
                    const __m256 imm16_8 = _mm256_set1_ps(16.0f);
                    const __m256 imm4096_8 = _mm256_set1_ps(4096.0f);
                    const __m256 fogMax8 = _mm256_set1_ps(0.99609375f);
                    const __m256 g56x8 = _mm256_set1_ps(g56a[0]);
                    const __m256 g56y8 = _mm256_set1_ps(g56a[1]);
                    const __m256 g28z8 = _mm256_set1_ps(g28a[2]);
                    const __m256 g28w8 = _mm256_set1_ps(g28a[3]);
                    const __m256i signMask8 = _mm256_set1_epi32(static_cast<int>(0x80000000u));
                    const __m256i fltMaxBits8 = _mm256_set1_epi32(0x7F7FFFFFu);
                    const __m256i mask16_8 = _mm256_set1_epi32(0xFFFF);

                    for (; k + 8u < count; k += 8u)
                    {
                        __m128 p0 = loadQ(vuData, top + 2u + k + 0u);
                        __m128 p1 = loadQ(vuData, top + 2u + k + 1u);
                        __m128 p2 = loadQ(vuData, top + 2u + k + 2u);
                        __m128 p3 = loadQ(vuData, top + 2u + k + 3u);
                        _MM_TRANSPOSE4_PS(p0, p1, p2, p3);
                        __m128 p4 = loadQ(vuData, top + 2u + k + 4u);
                        __m128 p5 = loadQ(vuData, top + 2u + k + 5u);
                        __m128 p6 = loadQ(vuData, top + 2u + k + 6u);
                        __m128 p7 = loadQ(vuData, top + 2u + k + 7u);
                        _MM_TRANSPOSE4_PS(p4, p5, p6, p7);

                        const __m256 px = _mm256_min_ps(_mm256_max_ps(_mm256_set_m128(p4, p0), fltLo8), fltHi8);
                        const __m256 py = _mm256_min_ps(_mm256_max_ps(_mm256_set_m128(p5, p1), fltLo8), fltHi8);
                        const __m256 pz = _mm256_min_ps(_mm256_max_ps(_mm256_set_m128(p6, p2), fltLo8), fltHi8);
                        const __m256i pwRaw = _mm256_castps_si256(_mm256_set_m128(p7, p3));

                        const __m256 clipX = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(c0x, px), _mm256_mul_ps(c1x, py)),
                                                           _mm256_add_ps(_mm256_mul_ps(c2x, pz), c3x));
                        const __m256 clipY = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(c0y, px), _mm256_mul_ps(c1y, py)),
                                                           _mm256_add_ps(_mm256_mul_ps(c2y, pz), c3y));
                        const __m256 clipZ = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(c0z, px), _mm256_mul_ps(c1z, py)),
                                                           _mm256_add_ps(_mm256_mul_ps(c2z, pz), c3z));
                        const __m256 clipW = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(c0w, px), _mm256_mul_ps(c1w, py)),
                                                           _mm256_add_ps(_mm256_mul_ps(c2w, pz), c3w));

                        const __m256 wZero = _mm256_cmp_ps(clipW, zero8, _CMP_EQ_OQ);
                        const __m256i fallbackQ = _mm256_or_si256(_mm256_and_si256(_mm256_castps_si256(clipW), signMask8), fltMaxBits8);
                        const __m256 q8 = _mm256_blendv_ps(_mm256_div_ps(ones8, clipW), _mm256_castsi256_ps(fallbackQ), wZero);

                        const __m256i ix8 = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_mul_ps(clipX, q8), imm16_8));
                        const __m256i iy8 = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_mul_ps(clipY, q8), imm16_8));
                        const __m256i iz8 = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_mul_ps(clipZ, q8), imm16_8));

                        const __m128 uv0 = loadQ(vuData, top + 130u + k + 0u);
                        const __m128 uv1 = loadQ(vuData, top + 130u + k + 1u);
                        const __m128 uv2 = loadQ(vuData, top + 130u + k + 2u);
                        const __m128 uv3 = loadQ(vuData, top + 130u + k + 3u);
                        const __m128 uv4 = loadQ(vuData, top + 130u + k + 4u);
                        const __m128 uv5 = loadQ(vuData, top + 130u + k + 5u);
                        const __m128 uv6 = loadQ(vuData, top + 130u + k + 6u);
                        const __m128 uv7 = loadQ(vuData, top + 130u + k + 7u);
                        const __m128 uv01 = _mm_movelh_ps(uv0, uv1);
                        const __m128 uv23 = _mm_movelh_ps(uv2, uv3);
                        const __m128 uv45 = _mm_movelh_ps(uv4, uv5);
                        const __m128 uv67 = _mm_movelh_ps(uv6, uv7);
                        const __m256 u8 = _mm256_set_m128(_mm_shuffle_ps(uv45, uv67, 0x88), _mm_shuffle_ps(uv01, uv23, 0x88));
                        const __m256 v8 = _mm256_set_m128(_mm_shuffle_ps(uv45, uv67, 0xDD), _mm_shuffle_ps(uv01, uv23, 0xDD));
                        const __m256 s8 = _mm256_mul_ps(_mm256_add_ps(u8, g56x8), q8);
                        const __m256 t8 = _mm256_mul_ps(_mm256_add_ps(v8, g56y8), q8);

                        const __m256 wf8 = _mm256_sub_ps(clipW, g28w8);
                        const __m256 fogScaled8 = _mm256_min_ps(_mm256_max_ps(_mm256_mul_ps(wf8, g28z8), zero8), fogMax8);
                        const __m256i fog12_8 = _mm256_cvttps_epi32(_mm256_mul_ps(fogScaled8, imm4096_8));
                        const __m256i posW16 = _mm256_srai_epi32(_mm256_slli_epi32(pwRaw, 16), 16);
                        const __m256i adcWords8 = _mm256_srai_epi32(_mm256_slli_epi32(_mm256_or_si256(fog12_8, posW16), 16), 16);

                        alignas(32) int32_t ixArr[8], iyArr[8];
                        alignas(32) uint32_t izArr[8], adcArr[8];
                        alignas(32) float sArr[8], tArr[8], qArr[8];
                        _mm256_store_si256(reinterpret_cast<__m256i *>(ixArr), _mm256_and_si256(ix8, mask16_8));
                        _mm256_store_si256(reinterpret_cast<__m256i *>(iyArr), _mm256_and_si256(iy8, mask16_8));
                        _mm256_store_si256(reinterpret_cast<__m256i *>(izArr), iz8);
                        _mm256_store_si256(reinterpret_cast<__m256i *>(adcArr), adcWords8);
                        _mm256_store_ps(sArr, s8);
                        _mm256_store_ps(tArr, t8);
                        _mm256_store_ps(qArr, q8);

                        for (uint32_t j = 0u; j < 8u; ++j)
                        {
                            alignas(16) uint32_t rgbaArr[4];
                            _mm_store_si128(reinterpret_cast<__m128i *>(rgbaArr),
                                            _mm_castps_si128(loadQ(vuData, top + 66u + k + j)));
                            msae_gs::DirectStripVertex &dv = directVerts[k + j];
                            dv.x = static_cast<float>(static_cast<uint16_t>(ixArr[j])) * (1.0f / 16.0f);
                            dv.y = static_cast<float>(static_cast<uint16_t>(iyArr[j])) * (1.0f / 16.0f);
                            dv.z = (directHdr.isXyzf2 != 0u) ? ((izArr[j] >> 4u) & 0xFFFFFFu) : izArr[j];
                            dv.s = sArr[j];
                            dv.t = tArr[j];
                            dv.q = qArr[j];
                            dv.r = static_cast<uint8_t>(rgbaArr[0] & 0xFFu);
                            dv.g = static_cast<uint8_t>(rgbaArr[1] & 0xFFu);
                            dv.b = static_cast<uint8_t>(rgbaArr[2] & 0xFFu);
                            dv.a = static_cast<uint8_t>(rgbaArr[3] & 0xFFu);
                            const uint32_t adcU = adcArr[j];
                            dv.fog = static_cast<uint8_t>((adcU >> 4u) & 0xFFu);
                            dv.adc = static_cast<uint8_t>((adcU >> 15u) & 1u);
                            dv.pad = 0u;
                            directAdcWords[k + j] = adcU;
                        }
                    }
#else
                    const __m128 c0x = _mm_set1_ps(c0a[0]), c0y = _mm_set1_ps(c0a[1]), c0z = _mm_set1_ps(c0a[2]), c0w = _mm_set1_ps(c0a[3]);
                    const __m128 c1x = _mm_set1_ps(c1a[0]), c1y = _mm_set1_ps(c1a[1]), c1z = _mm_set1_ps(c1a[2]), c1w = _mm_set1_ps(c1a[3]);
                    const __m128 c2x = _mm_set1_ps(c2a[0]), c2y = _mm_set1_ps(c2a[1]), c2z = _mm_set1_ps(c2a[2]), c2w = _mm_set1_ps(c2a[3]);
                    const __m128 c3x = _mm_set1_ps(c3a[0]), c3y = _mm_set1_ps(c3a[1]), c3z = _mm_set1_ps(c3a[2]), c3w = _mm_set1_ps(c3a[3]);
                    const __m128 g56x4 = _mm_set1_ps(g56a[0]);
                    const __m128 g56y4 = _mm_set1_ps(g56a[1]);
                    const __m128 g28z4 = _mm_set1_ps(g28a[2]);
                    const __m128 g28w4 = _mm_set1_ps(g28a[3]);
                    for (; k + 4u < count; k += 4u)
                    {
                        __m128 p0 = loadQ(vuData, top + 2u + k + 0u);
                        __m128 p1 = loadQ(vuData, top + 2u + k + 1u);
                        __m128 p2 = loadQ(vuData, top + 2u + k + 2u);
                        __m128 p3 = loadQ(vuData, top + 2u + k + 3u);
                        _MM_TRANSPOSE4_PS(p0, p1, p2, p3);
                        const __m128 px = _mm_min_ps(_mm_max_ps(p0, fltLo4), fltHi4);
                        const __m128 py = _mm_min_ps(_mm_max_ps(p1, fltLo4), fltHi4);
                        const __m128 pz = _mm_min_ps(_mm_max_ps(p2, fltLo4), fltHi4);

                        const __m128 clipX = _mm_add_ps(_mm_add_ps(_mm_mul_ps(c0x, px), _mm_mul_ps(c1x, py)), _mm_add_ps(_mm_mul_ps(c2x, pz), c3x));
                        const __m128 clipY = _mm_add_ps(_mm_add_ps(_mm_mul_ps(c0y, px), _mm_mul_ps(c1y, py)), _mm_add_ps(_mm_mul_ps(c2y, pz), c3y));
                        const __m128 clipZ = _mm_add_ps(_mm_add_ps(_mm_mul_ps(c0z, px), _mm_mul_ps(c1z, py)), _mm_add_ps(_mm_mul_ps(c2z, pz), c3z));
                        const __m128 clipW = _mm_add_ps(_mm_add_ps(_mm_mul_ps(c0w, px), _mm_mul_ps(c1w, py)), _mm_add_ps(_mm_mul_ps(c2w, pz), c3w));
                        const __m128 q4 = _mm_div_ps(ones, clipW);

                        const __m128i ix4 = _mm_cvttps_epi32(_mm_mul_ps(_mm_mul_ps(clipX, q4), immFtoi4));
                        const __m128i iy4 = _mm_cvttps_epi32(_mm_mul_ps(_mm_mul_ps(clipY, q4), immFtoi4));
                        const __m128i iz4 = _mm_cvttps_epi32(_mm_mul_ps(_mm_mul_ps(clipZ, q4), immFtoi4));

                        const __m128 uv01 = _mm_movelh_ps(loadQ(vuData, top + 130u + k + 0u), loadQ(vuData, top + 130u + k + 1u));
                        const __m128 uv23 = _mm_movelh_ps(loadQ(vuData, top + 130u + k + 2u), loadQ(vuData, top + 130u + k + 3u));
                        const __m128 s4 = _mm_mul_ps(_mm_add_ps(_mm_shuffle_ps(uv01, uv23, 0x88), g56x4), q4);
                        const __m128 t4 = _mm_mul_ps(_mm_add_ps(_mm_shuffle_ps(uv01, uv23, 0xDD), g56y4), q4);
                        const __m128 wf4 = _mm_sub_ps(clipW, g28w4);
                        const __m128i fog4 = _mm_cvttps_epi32(_mm_mul_ps(_mm_min_ps(_mm_max_ps(_mm_mul_ps(wf4, g28z4), zero), fogMax), immFtoi12));

                        alignas(16) int32_t ixArr[4], iyArr[4];
                        alignas(16) uint32_t izArr[4], fogArr[4];
                        alignas(16) float sArr[4], tArr[4], qArr[4], wArr[4];
                        _mm_store_si128(reinterpret_cast<__m128i *>(ixArr), ix4);
                        _mm_store_si128(reinterpret_cast<__m128i *>(iyArr), iy4);
                        _mm_store_si128(reinterpret_cast<__m128i *>(izArr), iz4);
                        _mm_store_si128(reinterpret_cast<__m128i *>(fogArr), fog4);
                        _mm_store_ps(sArr, s4);
                        _mm_store_ps(tArr, t4);
                        _mm_store_ps(qArr, q4);
                        _mm_store_ps(wArr, clipW);

                        for (uint32_t j = 0u; j < 4u; ++j)
                        {
                            float qv = qArr[j];
                            if (wArr[j] == 0.0f)
                            {
                                const uint32_t sign = (0x3F800000u ^ f32ToBits(wArr[j])) & 0x80000000u;
                                qv = bitsToF32(sign | 0x7F7FFFFFu);
                            }
                            alignas(16) uint32_t rgbaArr[4];
                            _mm_store_si128(reinterpret_cast<__m128i *>(rgbaArr),
                                            _mm_castps_si128(loadQ(vuData, top + 66u + k + j)));
                            const int32_t posW = s16(readU16(vuData, top + 2u + k + j, 3u));
                            const uint32_t adcU = static_cast<uint32_t>(s16(fogArr[j] | static_cast<uint32_t>(posW)));
                            msae_gs::DirectStripVertex &dv = directVerts[k + j];
                            dv.x = static_cast<float>(static_cast<uint16_t>(ixArr[j] & 0xFFFF)) * (1.0f / 16.0f);
                            dv.y = static_cast<float>(static_cast<uint16_t>(iyArr[j] & 0xFFFF)) * (1.0f / 16.0f);
                            dv.z = (directHdr.isXyzf2 != 0u) ? ((izArr[j] >> 4u) & 0xFFFFFFu) : izArr[j];
                            dv.s = sArr[j];
                            dv.t = tArr[j];
                            dv.q = qv;
                            dv.r = static_cast<uint8_t>(rgbaArr[0] & 0xFFu);
                            dv.g = static_cast<uint8_t>(rgbaArr[1] & 0xFFu);
                            dv.b = static_cast<uint8_t>(rgbaArr[2] & 0xFFu);
                            dv.a = static_cast<uint8_t>(rgbaArr[3] & 0xFFu);
                            dv.fog = static_cast<uint8_t>((adcU >> 4u) & 0xFFu);
                            dv.adc = static_cast<uint8_t>((adcU >> 15u) & 1u);
                            dv.pad = 0u;
                            directAdcWords[k + j] = adcU;
                        }
                    }
#endif
                }
                for (; k < count; ++k)
                {
                    const __m128 pos = loadQ(vuData, top + 2u + k);
                    const __m128 uv = loadQ(vuData, top + 130u + k);
                    const __m128 rgba = loadQ(vuData, top + 66u + k);

                    const __m128 px = clampFltMax(_mm_shuffle_ps(pos, pos, 0x00));
                    const __m128 py = clampFltMax(_mm_shuffle_ps(pos, pos, 0x55));
                    const __m128 pz = clampFltMax(_mm_shuffle_ps(pos, pos, 0xAA));

                    __m128 clipV;
                    if (k == 0u)
                    {
                        __m128 a = _mm_mul_ps(c3, ones);
                        a = _mm_add_ps(_mm_mul_ps(c0, px), a);
                        a = _mm_add_ps(_mm_mul_ps(c1, py), a);
                        clipV = _mm_add_ps(_mm_mul_ps(c2, pz), a);
                    }
                    else
                    {
                        __m128 a = _mm_mul_ps(c0, px);
                        a = _mm_add_ps(_mm_mul_ps(c1, py), a);
                        a = _mm_add_ps(_mm_mul_ps(c2, pz), a);
                        clipV = _mm_add_ps(_mm_mul_ps(c3, ones), a);
                    }

                    const __m128 wVec = _mm_shuffle_ps(clipV, clipV, 0xFF);
                    const float w = _mm_cvtss_f32(wVec);
                    float qVal;
                    if (w == 0.0f)
                    {
                        const uint32_t sign = (0x3F800000u ^ f32ToBits(w)) & 0x80000000u;
                        qVal = bitsToF32(sign | 0x7F7FFFFFu);
                    }
                    else
                    {
                        qVal = 1.0f / w;
                    }
                    const __m128 qVec = _mm_set1_ps(qVal);

                    const __m128 stSrc = _mm_add_ps(uv, g56);
                    const __m128 stq = _mm_mul_ps(_mm_shuffle_ps(stSrc, stZAndW, _MM_SHUFFLE(3, 2, 1, 0)), qVec);

                    const __m128 ndc = _mm_mul_ps(clipV, qVec);
                    const __m128i xyzI = _mm_cvttps_epi32(_mm_mul_ps(ndc, immFtoi4));

                    int32_t adcWord = 0;
                    if (useOverrideAdc && !gpuMode)
                    {
                        adcWord = static_cast<int32_t>(directAdcWords[k]);
                    }
                    else
                    {
                        const __m128 wf = _mm_sub_ss(wVec, g28w);
                        const __m128 fogScaled = _mm_min_ss(_mm_max_ss(_mm_mul_ss(wf, g28z), zero), fogMax);
                        const int32_t fog12 = _mm_cvtsi128_si32(_mm_cvttps_epi32(_mm_mul_ss(fogScaled, immFtoi12)));
                        const int32_t posW = s16(readU16(vuData, top + 2u + k, 3u));
                        const uint32_t overrideAdc15 = useOverrideAdc ? (directAdcWords[k] & 0x8000u) : 0u;
                        adcWord = s16(static_cast<uint32_t>(fog12 | posW) | overrideAdc15);
                        lastPw = posW;
                        lastAdc = adcWord;
                    }

                    if (writeToVuData)
                    {
                        const __m128i xyzOut = _mm_or_si128(
                            _mm_and_si128(xyzI, xyzLaneMask),
                            _mm_slli_si128(_mm_cvtsi32_si128(adcWord), 12));
                        const uint32_t outBase = ringA + 1u + 3u * k;
                        storeQ(vuData, outBase + 0u, stq);
                        storeQ(vuData, outBase + 1u, rgba);
                        storeQ(vuData, outBase + 2u, _mm_castsi128_ps(xyzOut));
                    }
                    else
                    {
                        alignas(16) float stqArr[4];
                        alignas(16) uint32_t rgbaArr[4];
                        alignas(16) uint32_t xyzArr[4];
                        _mm_store_ps(stqArr, stq);
                        _mm_store_si128(reinterpret_cast<__m128i *>(rgbaArr), _mm_castps_si128(rgba));
                        _mm_store_si128(reinterpret_cast<__m128i *>(xyzArr), xyzI);

                        msae_gs::DirectStripVertex &dv = directVerts[k];
                        const uint16_t vx = static_cast<uint16_t>(xyzArr[0] & 0xFFFFu);
                        const uint16_t vy = static_cast<uint16_t>(xyzArr[1] & 0xFFFFu);
                        dv.x = static_cast<float>(vx) * (1.0f / 16.0f);
                        dv.y = static_cast<float>(vy) * (1.0f / 16.0f);
                        dv.z = (directHdr.isXyzf2 != 0u)
                                   ? ((xyzArr[2] >> 4u) & 0xFFFFFFu)
                                   : xyzArr[2];
                        dv.s = stqArr[0];
                        dv.t = stqArr[1];
                        dv.q = stqArr[2];
                        dv.r = static_cast<uint8_t>(rgbaArr[0] & 0xFFu);
                        dv.g = static_cast<uint8_t>(rgbaArr[1] & 0xFFu);
                        dv.b = static_cast<uint8_t>(rgbaArr[2] & 0xFFu);
                        dv.a = static_cast<uint8_t>(rgbaArr[3] & 0xFFu);
                        const uint32_t adcU = static_cast<uint32_t>(adcWord);
                        dv.fog = static_cast<uint8_t>((adcU >> 4u) & 0xFFu);
                        dv.adc = static_cast<uint8_t>((adcU >> 15u) & 1u);
                        dv.pad = 0u;
                        directAdcWords[k] = adcU;
                    }
                    qReg = qVal;
                }
                if (writeToVuData)
                {
                    storeQ(vuData, ringA, loadQ(vuData, top + 1u));
                }
                if (!useOverrideAdc)
                {
                    vi[11] = lastPw;
                    vi[12] = lastAdc;
                }
            };

            const bool tryGpuVu1 =
                !kernelHleDiffEnabled() &&
                directMode &&
                ctx.gpuVu1Chunk != nullptr &&
                (directHdr.pre == 0u || (directHdr.primReg & 0x7u) == 4u);

            if (tryGpuVu1)
            {
                gpuMode = true;
                gpuHdr.vertexCount = count;
                gpuHdr.primReg = directHdr.primReg;
                gpuHdr.pre = directHdr.pre;
                gpuHdr.isXyzf2 = directHdr.isXyzf2;
                _mm_storeu_ps(&gpuHdr.mvp[0], c0);
                _mm_storeu_ps(&gpuHdr.mvp[4], c1);
                _mm_storeu_ps(&gpuHdr.mvp[8], c2);
                _mm_storeu_ps(&gpuHdr.mvp[12], c3);
                alignas(16) float g56a[4], g28a[4];
                _mm_store_ps(g56a, g56);
                _mm_store_ps(g28a, g28);
                gpuHdr.uvBiasX = g56a[0];
                gpuHdr.uvBiasY = g56a[1];
                gpuHdr.fogScale = g28a[2];
                gpuHdr.fogBias = g28a[3];
                if (state().hasOverlayAShadowMatrices)
                {
                    std::memcpy(gpuHdr.model, state().lastOverlayAModel, sizeof(gpuHdr.model));
                    std::memcpy(gpuHdr.vp, state().lastOverlayAVp, sizeof(gpuHdr.vp));
                    gpuHdr.shadowFlags = 0x06u; // world caster + valid VP
                }

                const __m128i rgbaByteMask = _mm_set1_epi32(0xFF);
                for (uint32_t k = 0u; k < count; ++k)
                {
                    const __m128 posV = clampFltMax(loadQ(vuData, top + 2u + k));
                    const __m128 uvV = loadQ(vuData, top + 130u + k);
                    const __m128i rgbaI = _mm_and_si128(_mm_castps_si128(loadQ(vuData, top + 66u + k)), rgbaByteMask);
                    const __m128i p16 = _mm_packs_epi32(rgbaI, rgbaI);
                    const uint32_t packedRgba = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(p16, p16)));
                    const uint16_t rawPosW = readU16(vuData, top + 2u + k, 3u);
                    directAdcWords[k] = static_cast<uint32_t>(rawPosW);
                    msae_gs::GpuVu1RawVertex &gv = gpuVerts[k];
                    static_assert(offsetof(msae_gs::GpuVu1RawVertex, u) == offsetof(msae_gs::GpuVu1RawVertex, px) + 12u,
                                  "GpuVu1RawVertex px..u layout");
                    _mm_storeu_ps(&gv.px, posV);
                    _mm_storel_pi(reinterpret_cast<__m64 *>(&gv.u), uvV);
                    std::memcpy(&gv.r, &packedRgba, sizeof(packedRgba));
                    gv.adc = static_cast<uint8_t>((rawPosW >> 15u) & 1u);
                    gv.pad0 = 0u;
                    gv.pad1 = 0u;
                    gv.packedNormal = 0u;
                }

                // Exact trailing registers from the last vertex (k = count - 1) without transforming 0..count-2.
                const __m128 lastPos = clampFltMax(loadQ(vuData, top + 2u + (count - 1u)));
                const __m128 lastClipV = mat4Mul3PlusW(c0, c1, c2, c3, lastPos);
                const __m128 lastWVec = _mm_shuffle_ps(lastClipV, lastClipV, 0xFF);
                const float lastW = _mm_cvtss_f32(lastWVec);
                if (lastW == 0.0f)
                {
                    const uint32_t sign = (0x3F800000u ^ f32ToBits(lastW)) & 0x80000000u;
                    qReg = bitsToF32(sign | 0x7F7FFFFFu);
                }
                else
                {
                    qReg = 1.0f / lastW;
                }
                const __m128 wf = _mm_sub_ss(lastWVec, g28w);
                const __m128 fogScaled = _mm_min_ss(_mm_max_ss(_mm_mul_ss(wf, g28z), zero), fogMax);
                const int32_t fog12 = _mm_cvtsi128_si32(_mm_cvttps_epi32(_mm_mul_ss(fogScaled, immFtoi12)));
                const int32_t lastPw = s16(readU16(vuData, top + 2u + (count - 1u), 3u));
                const int32_t lastAdc = s16(static_cast<uint32_t>(fog12 | lastPw));
                iReg = 0.99609375f;
                vi[8] = s16(top + 4u + count);
                vi[9] = s16(top + 4u + count);
                vi[10] = s16(ringA + 1u + 3u * count);
                vi[11] = lastPw;
                vi[12] = lastAdc;
                vi[13] = s16(ringA);
            }
            else
            {
                transformAndPack(!directMode, false);
                iReg = 0.99609375f;
                vi[8] = s16(top + 4u + count);
                vi[9] = s16(top + 4u + count);
                vi[10] = s16(ringA + 1u + 3u * count);
                vi[13] = s16(ringA);
            }

            auto readRingAdc = [&](int32_t qAddr) -> uint16_t
            {
                if (directMode)
                {
                    const int32_t rel = qAddr - static_cast<int32_t>(ringA + 3u);
                    if (rel >= 0 && (rel % 3) == 0)
                    {
                        const uint32_t idx = static_cast<uint32_t>(rel / 3);
                        if (idx < count)
                            return static_cast<uint16_t>(directAdcWords[idx] & 0xFFFFu);
                    }
                }
                return readU16(vuData, static_cast<uint32_t>(qAddr), 3u);
            };

            auto writeRingAdc = [&](int32_t qAddr, uint16_t val)
            {
                if (directMode)
                {
                    const int32_t rel = qAddr - static_cast<int32_t>(ringA + 3u);
                    if (rel >= 0 && (rel % 3) == 0)
                    {
                        const uint32_t idx = static_cast<uint32_t>(rel / 3);
                        if (idx < count)
                        {
                            directAdcWords[idx] = (directAdcWords[idx] & ~0xFFFFu) | static_cast<uint32_t>(val);
                            const uint8_t adcBit = static_cast<uint8_t>((val >> 15u) & 1u);
                            if (gpuMode)
                                gpuVerts[idx].adc = adcBit;
                            else
                                directVerts[idx].adc = adcBit;
                            return;
                        }
                    }
                }
                writeU16(vuData, static_cast<uint32_t>(qAddr), 3u, val);
            };

            // ---- 0x1cd0..0x1d10: optional 0x0c38 secondary clip/ADC pass ----
            const int32_t clipStatus = s16(readU16(vuData, 92u, 0u));
            vi[1] = vi04 & 128;
            vi[2] = clipStatus;
            vi[15] = 930; // 0x1d10 / 8

            if (vi[1] == 0)
                vi[14] = 737;

            if (vi[1] == 0 && vi[2] != 0)
            {
                const __m128 cvf5 = clampFltMax(loadQ(vuData, 80u));
                const __m128 cvf6 = clampFltMax(loadQ(vuData, 81u));
                const __m128 cvf7 = clampFltMax(loadQ(vuData, 82u));
                const __m128 cvf8 = clampFltMax(loadQ(vuData, 83u));

                bool guardBandAllInside = (count >= 2u);
                if (guardBandAllInside)
                {
                    __m128 colX = cvf5, colY = cvf6, colZ = cvf7, colW = cvf8;
                    _MM_TRANSPOSE4_PS(colX, colY, colZ, colW);
                    const __m128 c0x = _mm_shuffle_ps(colX, colX, 0x00);
                    const __m128 c1x = _mm_shuffle_ps(colX, colX, 0x55);
                    const __m128 c2x = _mm_shuffle_ps(colX, colX, 0xAA);
                    const __m128 c3x = _mm_shuffle_ps(colX, colX, 0xFF);
                    const __m128 c0y = _mm_shuffle_ps(colY, colY, 0x00);
                    const __m128 c1y = _mm_shuffle_ps(colY, colY, 0x55);
                    const __m128 c2y = _mm_shuffle_ps(colY, colY, 0xAA);
                    const __m128 c3y = _mm_shuffle_ps(colY, colY, 0xFF);
                    const __m128 c0z = _mm_shuffle_ps(colZ, colZ, 0x00);
                    const __m128 c1z = _mm_shuffle_ps(colZ, colZ, 0x55);
                    const __m128 c2z = _mm_shuffle_ps(colZ, colZ, 0xAA);
                    const __m128 c3z = _mm_shuffle_ps(colZ, colZ, 0xFF);
                    const __m128 c0w = _mm_shuffle_ps(colW, colW, 0x00);
                    const __m128 c1w = _mm_shuffle_ps(colW, colW, 0x55);
                    const __m128 c2w = _mm_shuffle_ps(colW, colW, 0xAA);
                    const __m128 c3w = _mm_shuffle_ps(colW, colW, 0xFF);

                    const __m128i absMask = _mm_set1_epi32(0x7FFFFFFF);
                    const __m128i expMask = _mm_set1_epi32(0x7F800000);
                    const __m128i zeroLimit = _mm_set1_epi32(0x007FFFFF);
                    const __m128i zeroI = _mm_setzero_si128();

                    uint32_t k = 0u;
                    for (; k + 4u <= count; k += 4u)
                    {
                        __m128 v0 = loadQ(vuData, top + 2u + k + 0u);
                        __m128 v1 = loadQ(vuData, top + 2u + k + 1u);
                        __m128 v2 = loadQ(vuData, top + 2u + k + 2u);
                        __m128 v3 = loadQ(vuData, top + 2u + k + 3u);
                        _MM_TRANSPOSE4_PS(v0, v1, v2, v3);
                        const __m128 px = clampFltMax(v0);
                        const __m128 py = clampFltMax(v1);
                        const __m128 pz = clampFltMax(v2);

                        const __m128 cx = _mm_add_ps(c3x, _mm_add_ps(_mm_mul_ps(c2x, pz), _mm_add_ps(_mm_mul_ps(c1x, py), _mm_mul_ps(c0x, px))));
                        const __m128 cy = _mm_add_ps(c3y, _mm_add_ps(_mm_mul_ps(c2y, pz), _mm_add_ps(_mm_mul_ps(c1y, py), _mm_mul_ps(c0y, px))));
                        const __m128 cz = _mm_add_ps(c3z, _mm_add_ps(_mm_mul_ps(c2z, pz), _mm_add_ps(_mm_mul_ps(c1z, py), _mm_mul_ps(c0z, px))));
                        const __m128 cw = _mm_add_ps(c3w, _mm_add_ps(_mm_mul_ps(c2w, pz), _mm_add_ps(_mm_mul_ps(c1w, py), _mm_mul_ps(c0w, px))));

                        const __m128i wAbs = _mm_and_si128(_mm_castps_si128(cw), absMask);
                        const __m128i wExpZero = _mm_cmpeq_epi32(_mm_and_si128(wAbs, expMask), zeroI);
                        const __m128i limit = _mm_or_si128(_mm_and_si128(wExpZero, zeroLimit),
                                                           _mm_andnot_si128(wExpZero, wAbs));
                        const __m128i failX = _mm_cmpgt_epi32(_mm_and_si128(_mm_castps_si128(cx), absMask), limit);
                        const __m128i failY = _mm_cmpgt_epi32(_mm_and_si128(_mm_castps_si128(cy), absMask), limit);
                        const __m128i failZ = _mm_cmpgt_epi32(_mm_and_si128(_mm_castps_si128(cz), absMask), limit);
                        const __m128i failAny = _mm_or_si128(_mm_or_si128(failX, failY), failZ);
                        if (_mm_movemask_epi8(failAny) != 0)
                        {
                            guardBandAllInside = false;
                            break;
                        }
                    }
                    if (guardBandAllInside)
                    {
                        for (; k < count; ++k)
                        {
                            const __m128 c = mat4Mul3PlusW(cvf5, cvf6, cvf7, cvf8, loadQ(vuData, top + 2u + k));
                            const __m128 cwVec = _mm_shuffle_ps(c, c, 0xFF);
                            const __m128i cAbs = _mm_and_si128(_mm_castps_si128(c), absMask);
                            const __m128i wAbs = _mm_and_si128(_mm_castps_si128(cwVec), absMask);
                            const __m128i wExpZero = _mm_cmpeq_epi32(_mm_and_si128(wAbs, expMask), zeroI);
                            const __m128i limit = _mm_or_si128(_mm_and_si128(wExpZero, zeroLimit),
                                                               _mm_andnot_si128(wExpZero, wAbs));
                            const __m128i fail = _mm_cmpgt_epi32(cAbs, limit);
                            if ((_mm_movemask_epi8(fail) & 0x0FFF) != 0)
                            {
                                guardBandAllInside = false;
                                break;
                            }
                        }
                    }
                }

                if (guardBandAllInside)
                {
                    const int32_t baseRing = s16(readU16(vuData, 32u, 0u));
                    const int32_t r0 = s16(static_cast<uint32_t>(baseRing + 3));
                    const int32_t r1 = r0 + 3;
                    writeRingAdc(r0, static_cast<uint16_t>(readRingAdc(r0) | 0x8000u));
                    writeRingAdc(r1, static_cast<uint16_t>(readRingAdc(r1) | 0x8000u));
                    clip = (count >= 4u) ? 0u : ((clip << (6u * count)) & 0xFFFFFFu);
                    vi[4] = -32768;
                    vi[7] = s16(static_cast<uint32_t>(r0 + 3 * static_cast<int32_t>(count)));
                    vi[10] = s16(top + 4u + count);
                    vi[3] = vi[10];
                    vi[2] = s16(readRingAdc(vi[7]));
                }
                else
                {
                // 0x0c38..0x0d50
                int32_t cVi07 = s16(readU16(vuData, 32u, 0u));
                int32_t cVi03 = static_cast<int32_t>(top);
                int32_t cVi04 = 0x7FFF;
                int32_t cVi10 = s16(readU16(vuData, top + 1u, 0u));
                cVi07 = s16(static_cast<uint32_t>(cVi07 + 3));
                cVi03 = s16(static_cast<uint32_t>(cVi03 + 2));
                int32_t cVi02 = s16(readRingAdc(cVi07));
                cVi10 &= cVi04;
                cVi04 = s16(static_cast<uint32_t>(cVi04 + 1)); // -32768 (0x8000)

                __m128 cvf13 = loadQ(vuData, static_cast<uint32_t>(cVi03));
                cVi03 = s16(static_cast<uint32_t>(cVi03 + 1));

                cVi02 = s16(static_cast<uint32_t>(cVi02 | cVi04));
                writeRingAdc(cVi07, static_cast<uint16_t>(cVi02));
                cVi02 = s16(readRingAdc(cVi07 + 3));

                __m128 cvf14 = mat4Mul3PlusW(cvf5, cvf6, cvf7, cvf8, cvf13);

                const __m128 cvf9 = loadQ(vuData, 84u);
                const __m128 cvf10 = loadQ(vuData, 85u);
                const __m128 cvf11 = loadQ(vuData, 86u);
                const __m128 cvf12 = loadQ(vuData, 87u);

                cVi02 = s16(static_cast<uint32_t>(cVi02 | cVi04));
                writeRingAdc(cVi07 + 3, static_cast<uint16_t>(cVi02));

                cvf13 = loadQ(vuData, static_cast<uint32_t>(cVi03));
                cVi03 = s16(static_cast<uint32_t>(cVi03 + 1));
                __m128 cvf17 = loadQ(vuData, static_cast<uint32_t>(cVi03 - 2));
                cVi02 = s16(readRingAdc(cVi07));
                cVi10 = s16(static_cast<uint32_t>(cVi10 + cVi03));

                __m128 cvf15 = _mm_setzero_ps();
                __m128 cvf16 = _mm_setzero_ps();
                __m128 cvf18 = _mm_setzero_ps();
                __m128 cvf19 = _mm_setzero_ps();
                __m128 cvf20 = _mm_setzero_ps();
                int32_t cVi05 = vi[5];

                do
                {
                    alignas(16) float f14[4];
                    _mm_store_ps(f14, cvf14);
                    clipStep(clip, cvf14, f14[3]);
                    cVi07 = s16(static_cast<uint32_t>(cVi07 + 3));

                    cvf15 = loadQ(vuData, static_cast<uint32_t>(cVi03 - 4));
                    cvf16 = loadQ(vuData, static_cast<uint32_t>(cVi03 - 3));
                    const bool takeClipBranch = (cVi02 >= 0);

                    cvf14 = mat4Mul3PlusW(cvf5, cvf6, cvf7, cvf8, cvf13);
                    cvf13 = loadQ(vuData, static_cast<uint32_t>(cVi03));
                    cVi03 = s16(static_cast<uint32_t>(cVi03 + 1));

                    if (takeClipBranch)
                    {
                        if ((clip & 0x03FFFFu) == 0u)
                        {
                            vi[1] = 0;
                        }
                        else if (((clip | 0xFFEFBEu) == 0xFFFFFFu) ||
                                 ((clip | 0xFFDF7Du) == 0xFFFFFFu) ||
                                 ((clip | 0xFFBEFBu) == 0xFFFFFFu) ||
                                 ((clip | 0xFF7DF7u) == 0xFFFFFFu) ||
                                 ((clip | 0xFEFBEFu) == 0xFFFFFFu) ||
                                 ((clip | 0xFDF7DFu) == 0xFFFFFFu))
                        {
                            vi[1] = 1;
                            cVi05 = s16(static_cast<uint32_t>(cVi02 | cVi04));
                            writeRingAdc(cVi07 - 3, static_cast<uint16_t>(cVi05));
                        }
                        else
                        {
                            // Compute cvf18, cvf19, cvf20 in 84..87 space and clip.
                            cvf18 = mat4Mul3PlusW(cvf9, cvf10, cvf11, cvf12, cvf15);
                            cvf19 = mat4Mul3PlusW(cvf9, cvf10, cvf11, cvf12, cvf16);
                            cvf20 = mat4Mul3PlusW(cvf9, cvf10, cvf11, cvf12, cvf17);
                            const __m128 next15 = mat4Mul3PlusW(cvf5, cvf6, cvf7, cvf8, cvf16);
                            {
                                alignas(16) float f18[4], f19[4], f20[4];
                                _mm_store_ps(f18, cvf18);
                                _mm_store_ps(f19, cvf19);
                                _mm_store_ps(f20, cvf20);
                                clipStep(clip, cvf18, f18[3]);
                                clipStep(clip, cvf19, f19[3]);
                                clipStep(clip, cvf20, f20[3]);
                            }
                            cvf15 = next15;
                            cvf16 = mat4Mul3PlusW(cvf5, cvf6, cvf7, cvf8, cvf17);
                            vi[1] = ((clip & 0x03FFFFu) != 0u) ? 1 : 0;
                            if (vi[1] != 0)
                            {
                                // Rare polygon clipper at 0x0e60 (BAL 0x0ea0): materialize ring and hand off to JIT.
                                if (directMode)
                                {
                                    transformAndPack(true, true);
                                    if (gpuMode)
                                    {
                                        cVi02 = s16(readU16(vuData, static_cast<uint32_t>(cVi07 - 3), 3u));
                                    }
                                }
                                if (!kernelHleDiffEnabled())
                                {
                                    _mm_storeu_ps(st->vf[5], cvf5);
                                    _mm_storeu_ps(st->vf[6], cvf6);
                                    _mm_storeu_ps(st->vf[7], cvf7);
                                    _mm_storeu_ps(st->vf[8], cvf8);
                                    _mm_storeu_ps(st->vf[9], cvf9);
                                    _mm_storeu_ps(st->vf[10], cvf10);
                                    _mm_storeu_ps(st->vf[11], cvf11);
                                    _mm_storeu_ps(st->vf[12], cvf12);
                                    _mm_storeu_ps(st->vf[13], cvf13);
                                    _mm_storeu_ps(st->vf[14], cvf14);
                                    _mm_storeu_ps(st->vf[15], cvf15);
                                    _mm_storeu_ps(st->vf[16], cvf16);
                                    _mm_storeu_ps(st->vf[17], cvf17);
                                    _mm_storeu_ps(st->vf[18], cvf18);
                                    _mm_storeu_ps(st->vf[19], cvf19);
                                    _mm_storeu_ps(st->vf[20], cvf20);
                                    _mm_storeu_ps(st->vf[1], c0);
                                    _mm_storeu_ps(st->vf[2], c1);
                                    _mm_storeu_ps(st->vf[3], c2);
                                    _mm_storeu_ps(st->vf[4], c3);
                                    _mm_storeu_ps(st->acc, acc);
                                    st->q = qReg;
                                    st->i = iReg;
                                    st->clip = clip;
                                    st->vi[1] = vi[1];
                                    st->vi[2] = cVi02;
                                    st->vi[3] = cVi03;
                                    st->vi[4] = cVi04;
                                    st->vi[5] = cVi05;
                                    st->vi[6] = vi[6];
                                    st->vi[7] = cVi07;
                                    st->vi[8] = vi[8];
                                    st->vi[9] = vi[9];
                                    st->vi[10] = cVi10;
                                    st->vi[11] = vi[11];
                                    st->vi[12] = vi[12];
                                    st->vi[13] = vi[13];
                                    st->vi[14] = 737;
                                    st->vi[15] = 930;
                                    st->pc = 0x0e60u;
                                }
                                return false;
                            }
                            cvf17 = loadQ(vuData, static_cast<uint32_t>(cVi03 - 2));
                            {
                                alignas(16) float f15[4], f16[4];
                                _mm_store_ps(f15, cvf15);
                                _mm_store_ps(f16, cvf16);
                                clipStep(clip, cvf15, f15[3]);
                                clipStep(clip, cvf16, f16[3]);
                            }
                            if (cVi03 == cVi10)
                            {
                                cVi02 = s16(readRingAdc(cVi07));
                                break;
                            }
                            cVi02 = s16(readRingAdc(cVi07));
                            continue;
                        }
                    }

                    cvf17 = loadQ(vuData, static_cast<uint32_t>(cVi03 - 2));
                    cVi02 = s16(readRingAdc(cVi07));
                } while (cVi03 != cVi10);

                vi[2] = cVi02;
                vi[3] = cVi03;
                vi[4] = cVi04;
                vi[5] = cVi05;
                vi[7] = cVi07;
                vi[10] = cVi10;
                }
            }

            // ---- 0x1d10 BAL 0x1f60: kick header + swap ring pair + kick ring (or Direct VBO) ----
            const uint32_t hdrQ = readU16(vuData, 92u, 1u) & 0x3FFu;
            const uint16_t rawRingA = readU16(vuData, 32u, 0u);
            const uint16_t rawRingB = readU16(vuData, 32u, 1u);

            ctx.xgkick(ctx.xgkickUser, hdrQ);
            writeU16(vuData, 32u, 1u, rawRingA);
            writeU16(vuData, 32u, 0u, rawRingB);
            const bool submitted =
                gpuMode
                    ? ctx.gpuVu1Chunk(ctx.xgkickUser, &gpuHdr, gpuVerts)
                    : (directMode && ctx.directTriStrip(ctx.xgkickUser, &directHdr, directVerts));
            if (!submitted)
            {
                if (directMode)
                {
                    transformAndPack(true, true);
                }
                ctx.xgkick(ctx.xgkickUser, static_cast<uint32_t>(rawRingA));
            }

            // ---- 0x1d20 -> 0x1c18 E-bit stop ----
            vi[1] = s16(hdrQ);
            vi[2] = s16(rawRingA);
            vi[3] = s16(rawRingB);
            vi[4] = s16(readU16(vuData, 56u, 2u));
            vi[5] = 1;
            vi[13] = s16(rawRingA);
            vi[15] = 932;

            for (uint32_t r = 1u; r < 16u; ++r)
                st->vi[r] = vi[r];
            _mm_storeu_ps(st->vf[1], c0);
            _mm_storeu_ps(st->vf[2], c1);
            _mm_storeu_ps(st->vf[3], c2);
            _mm_storeu_ps(st->vf[4], c3);
            _mm_storeu_ps(st->vf[11], vf[11]);
            st->q = qReg;
            st->i = iReg;
            st->clip = clip;
            st->pc = 0x1c28u;
            ctx.cyclesExecuted = 150ull + static_cast<uint64_t>(count) * 40ull;
            return true;
        }

        bool runLoaderLeg1b40(Vu1HleLegContext &ctx)
        {
            VU1State *st = ctx.state;
            uint8_t *vuData = ctx.vuData;

            const int32_t vi04 = s16(readU16(vuData, 56u, 2u));
            // Bit 5 (0x20) calls 0x0098 (rare); fall back to JIT before any mutation.
            if ((vi04 & 0x20) != 0)
                return false;

            const uint32_t top = st->top & 0x3FFu;
            int32_t vi01 = static_cast<int32_t>(top);
            int32_t vi02 = 0;
            int32_t vi03 = 2;
            int32_t vi05 = s16(static_cast<uint32_t>(st->vi[5]));
            int32_t vi06 = s16(static_cast<uint32_t>(st->vi[6]));
            int32_t vi08 = s16(readU16(vuData, top, 0u));
            int32_t vi15 = s16(static_cast<uint32_t>(st->vi[15]));

            vi02 = vi04 & vi03;
            vi03 = 32;
            if (vi02 != 0)
            {
                // 0x1b70 -> BAL-equivalent to 0x0000
                vi15 = 880;
                uint16_t dstBlock = readU16(vuData, 32u, 0u);
                const uint16_t kickBlock = dstBlock;
                storeQ(vuData, dstBlock, loadQ(vuData, static_cast<uint32_t>(vi01)));
                vi01 = s16(static_cast<uint32_t>(vi01 + 1));
                dstBlock = static_cast<uint16_t>(dstBlock + 1u);
                vi05 = 0x7FFF;
                vi08 &= vi05;
                vi06 = s16(kickBlock);
                do
                {
                    const __m128 q0 = loadQ(vuData, static_cast<uint32_t>(vi01));
                    vi01 = s16(static_cast<uint32_t>(vi01 + 1));
                    vi08 = s16(static_cast<uint32_t>(vi08 - 2));
                    const __m128 q1 = loadQ(vuData, static_cast<uint32_t>(vi01));
                    vi01 = s16(static_cast<uint32_t>(vi01 + 1));
                    storeQ(vuData, dstBlock, q0);
                    dstBlock = static_cast<uint16_t>(dstBlock + 1u);
                    storeQ(vuData, dstBlock, q1);
                    dstBlock = static_cast<uint16_t>(dstBlock + 1u);
                } while (vi08 > 0);
                const uint16_t oldY = readU16(vuData, 32u, 1u);
                vi08 = s16(oldY);
                ctx.xgkick(ctx.xgkickUser, kickBlock & 0x3FFu);
                writeU16(vuData, 32u, 1u, kickBlock);
                writeU16(vuData, 32u, 0u, oldY);
                vi02 = s16(dstBlock);
            }

            vi02 = vi04 & vi03; // vi04 & 32 (known 0)
            vi03 = 1;
            vi01 = static_cast<int32_t>(top); // 0x1b98 delay slot XTOP vi01

            // 0x1ba0..0x1bb0
            const __m128 eyeX = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
            vi01 = 52;
            vi02 = vi04 & vi03;
            writeU16(vuData, 92u, 1u, 52u);
            vi15 = 891;

            if (vi02 != 0)
            {
                // 0x06a8: fast translation-only concat using col 3 = q51
                const __m128 v20 = loadQ(vuData, 51u);
                const __m128 m12 = loadQ(vuData, 12u), m13 = loadQ(vuData, 13u), m14 = loadQ(vuData, 14u), m15 = loadQ(vuData, 15u);
                const __m128 m8 = loadQ(vuData, 8u), m9 = loadQ(vuData, 9u), m10 = loadQ(vuData, 10u), m11 = loadQ(vuData, 11u);
                const __m128 m16 = loadQ(vuData, 16u), m17 = loadQ(vuData, 17u), m18 = loadQ(vuData, 18u), m19 = loadQ(vuData, 19u);
                const __m128 m4 = loadQ(vuData, 4u), m5 = loadQ(vuData, 5u), m6 = loadQ(vuData, 6u), m7 = loadQ(vuData, 7u);

                State &hs = state();
                _mm_storeu_ps(&hs.lastOverlayAVp[0], m4);
                _mm_storeu_ps(&hs.lastOverlayAVp[4], m5);
                _mm_storeu_ps(&hs.lastOverlayAVp[8], m6);
                _mm_storeu_ps(&hs.lastOverlayAVp[12], m7);
                _mm_storeu_ps(&hs.lastOverlayAModel[0], _mm_set_ps(0.0f, 0.0f, 0.0f, 1.0f));
                _mm_storeu_ps(&hs.lastOverlayAModel[4], _mm_set_ps(0.0f, 0.0f, 1.0f, 0.0f));
                _mm_storeu_ps(&hs.lastOverlayAModel[8], _mm_set_ps(0.0f, 1.0f, 0.0f, 0.0f));
                _mm_storeu_ps(&hs.lastOverlayAModel[12], v20);
                hs.hasOverlayAShadowMatrices = true;

                storeQ(vuData, 84u, m12);
                storeQ(vuData, 85u, m13);
                storeQ(vuData, 86u, m14);
                storeQ(vuData, 87u, mat4Mul4(m12, m13, m14, m15, v20));

                storeQ(vuData, 80u, m8);
                storeQ(vuData, 81u, m9);
                storeQ(vuData, 82u, m10);
                storeQ(vuData, 83u, mat4Mul4(m8, m9, m10, m11, v20));

                storeQ(vuData, 88u, m16);
                storeQ(vuData, 89u, m17);
                storeQ(vuData, 90u, m18);
                storeQ(vuData, 91u, mat4Mul4(m16, m17, m18, m19, v20));

                _mm_storeu_ps(st->vf[1], m4);
                _mm_storeu_ps(st->vf[2], m5);
                _mm_storeu_ps(st->vf[3], m6);
                _mm_storeu_ps(st->vf[4], mat4Mul4(m4, m5, m6, m7, v20));
            }
            else
            {
                // 0x0480: full 4x4 matrix concat against q48..51
                const __m128 v17 = loadQ(vuData, 48u), v18 = loadQ(vuData, 49u), v19 = loadQ(vuData, 50u), v20 = loadQ(vuData, 51u);
                const __m128 m12 = loadQ(vuData, 12u), m13 = loadQ(vuData, 13u), m14 = loadQ(vuData, 14u), m15 = loadQ(vuData, 15u);
                const __m128 m8 = loadQ(vuData, 8u), m9 = loadQ(vuData, 9u), m10 = loadQ(vuData, 10u), m11 = loadQ(vuData, 11u);
                const __m128 m16 = loadQ(vuData, 16u), m17 = loadQ(vuData, 17u), m18 = loadQ(vuData, 18u), m19 = loadQ(vuData, 19u);
                const __m128 m4 = loadQ(vuData, 4u), m5 = loadQ(vuData, 5u), m6 = loadQ(vuData, 6u), m7 = loadQ(vuData, 7u);

                State &hs = state();
                _mm_storeu_ps(&hs.lastOverlayAVp[0], m4);
                _mm_storeu_ps(&hs.lastOverlayAVp[4], m5);
                _mm_storeu_ps(&hs.lastOverlayAVp[8], m6);
                _mm_storeu_ps(&hs.lastOverlayAVp[12], m7);
                _mm_storeu_ps(&hs.lastOverlayAModel[0], v17);
                _mm_storeu_ps(&hs.lastOverlayAModel[4], v18);
                _mm_storeu_ps(&hs.lastOverlayAModel[8], v19);
                _mm_storeu_ps(&hs.lastOverlayAModel[12], v20);
                hs.hasOverlayAShadowMatrices = true;

                storeQ(vuData, 84u, mat4Mul4(m12, m13, m14, m15, v17));
                storeQ(vuData, 85u, mat4Mul4(m12, m13, m14, m15, v18));
                storeQ(vuData, 86u, mat4Mul4(m12, m13, m14, m15, v19));
                storeQ(vuData, 87u, mat4Mul4(m12, m13, m14, m15, v20));

                storeQ(vuData, 80u, mat4Mul4(m8, m9, m10, m11, v17));
                storeQ(vuData, 81u, mat4Mul4(m8, m9, m10, m11, v18));
                storeQ(vuData, 82u, mat4Mul4(m8, m9, m10, m11, v19));
                storeQ(vuData, 83u, mat4Mul4(m8, m9, m10, m11, v20));

                storeQ(vuData, 88u, mat4Mul4(m16, m17, m18, m19, v17));
                storeQ(vuData, 89u, mat4Mul4(m16, m17, m18, m19, v18));
                storeQ(vuData, 90u, mat4Mul4(m16, m17, m18, m19, v19));
                storeQ(vuData, 91u, mat4Mul4(m16, m17, m18, m19, v20));

                _mm_storeu_ps(st->vf[1], mat4Mul4(m4, m5, m6, m7, v17));
                _mm_storeu_ps(st->vf[2], mat4Mul4(m4, m5, m6, m7, v18));
                _mm_storeu_ps(st->vf[3], mat4Mul4(m4, m5, m6, m7, v19));
                _mm_storeu_ps(st->vf[4], mat4Mul4(m4, m5, m6, m7, v20));
            }

            // 0x1bd8..0x1c10
            const __m128 vf29 = _mm_set_ps(1.0f, 0.0f, 0.0f, 1.0f);
            const __m128 vf30 = _mm_set_ps(1.0f, 0.0f, 1.0f, 0.0f);
            const __m128 vf31 = _mm_set_ps(1.0f, 1.0f, 0.0f, 0.0f);
            _mm_storeu_ps(st->vf[29], vf29);
            _mm_storeu_ps(st->vf[30], vf30);
            _mm_storeu_ps(st->vf[31], vf31);

            vi01 = 512;
            vi02 = vi01 & vi04;
            if (vi02 == 0)
            {
                storeQ(vuData, 57u, vf29);
                storeQ(vuData, 58u, vf30);
                storeQ(vuData, 59u, vf31);
            }
            (void)eyeX;

            st->vi[1] = vi01;
            st->vi[2] = vi02;
            st->vi[3] = vi03;
            st->vi[4] = vi04;
            st->vi[5] = 1;
            st->vi[6] = vi06;
            st->vi[8] = vi08;
            st->vi[15] = vi15;
            st->pc = 0x1c28u;
            ctx.cyclesExecuted = 105ull;
            return true;
        }
    }

    bool kernelHleEnabled()
    {
        static const bool s_on = []()
        {
            const char *v = std::getenv("MSAE_VU1_HLE_KERNEL");
            return !(v != nullptr && v[0] == '0' && v[1] == '\0');
        }();
        return s_on;
    }

    bool kernelHleDiffEnabled()
    {
        static const bool s_diff = []()
        {
            const char *v = std::getenv("MSAE_VU1_HLE_DIFF");
            return v != nullptr && v[0] != '\0' && v[0] != '0';
        }();
        return s_diff;
    }

    namespace
    {
        std::atomic<int> g_directVboOverride{-1};
    }

    bool directVboEnabled()
    {
        const int ov = g_directVboOverride.load(std::memory_order_acquire);
        if (ov >= 0)
            return ov != 0;
        static const bool s_direct = []()
        {
            if (const char *v = std::getenv("MSAE_DIRECT_VBO"))
                return v[0] != '\0' && v[0] != '0';
            if (const char *gs = std::getenv("MSAE_GS_BACKEND"))
            {
                if (std::strcmp(gs, "cpu") == 0)
                    return false;
            }
            if (const char *ds = std::getenv("MSAE_DYNAMIC_SHADOWS"))
            {
                if (ds[0] == '0' && ds[1] == '\0')
                    return false;
            }
            if (const char *dd = std::getenv("MSAE_DECOMP_DIFF"))
            {
                if (dd[0] != '\0' && dd[0] != '0')
                    return false;
            }
            if (kernelHleDiffEnabled())
                return false;
            return true;
        }();
        return s_direct;
    }

    bool gpuVu1HleEnabled()
    {
        static const bool s_gpuVu1 = []()
        {
            if (kernelHleDiffEnabled())
                return false;
            const char *v = std::getenv("MSAE_GPU_VU1_HLE");
            if (v != nullptr && v[0] == '0' && v[1] == '\0')
                return false;
            return true;
        }();
        return s_gpuVu1 && directVboEnabled();
    }

    void setDirectVboOverrideForTests(int mode)
    {
        g_directVboOverride.store(mode, std::memory_order_release);
    }

    bool tryRunOverlayALeg(Vu1HleLegContext &ctx)
    {
        if (ctx.state == nullptr || ctx.vuData == nullptr || ctx.dataSize < 0x4000u ||
            ctx.xgkick == nullptr)
        {
            return false;
        }
        const uint32_t pc = ctx.state->pc;
        if (pc != 0x1c28u && pc != 0x1b40u)
            return false;
        if (!isOverlayACode(ctx))
            return false;

        if (pc == 0x1c28u)
            return runBodyLeg1c28(ctx);
        return runLoaderLeg1b40(ctx);
    }
}
