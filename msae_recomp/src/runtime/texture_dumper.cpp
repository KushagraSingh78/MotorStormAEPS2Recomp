#include "texture_dumper.h"

#include "runtime/gs/gs_tex_replace.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <raylib.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace
{
    inline uint16_t readU16LE(const uint8_t *p, size_t off)
    {
        uint16_t v = 0u;
        std::memcpy(&v, p + off, sizeof(v));
        return v;
    }

    inline uint32_t readU32LE(const uint8_t *p, size_t off)
    {
        uint32_t v = 0u;
        std::memcpy(&v, p + off, sizeof(v));
        return v;
    }

    inline uint64_t readU64LE(const uint8_t *p, size_t off)
    {
        uint64_t v = 0ull;
        std::memcpy(&v, p + off, sizeof(v));
        return v;
    }

    struct PakEntry
    {
        std::string name;
        uint32_t offset = 0u;
        uint32_t size = 0u;
    };

    bool endsWithInsensitive(const std::string &s, const char *suffix)
    {
        const size_t slen = std::strlen(suffix);
        if (s.size() < slen)
            return false;
        const size_t start = s.size() - slen;
        for (size_t i = 0u; i < slen; ++i)
        {
            if (std::tolower(static_cast<unsigned char>(s[start + i])) !=
                std::tolower(static_cast<unsigned char>(suffix[i])))
            {
                return false;
            }
        }
        return true;
    }

    std::string sanitizeStem(const std::string &pakPath)
    {
        std::string base = pakPath;
        const size_t slash = base.find_last_of("\\/");
        if (slash != std::string::npos)
            base = base.substr(slash + 1u);
        const size_t dot = base.find('.');
        if (dot != std::string::npos)
            base = base.substr(0u, dot);

        std::string out;
        out.reserve(std::min<size_t>(base.size(), 48u));
        for (char ch : base)
        {
            if (out.size() >= 48u)
                break;
            const unsigned char u = static_cast<unsigned char>(ch);
            if (std::isalnum(u) || ch == '_' || ch == '-')
                out.push_back(ch);
            else
                out.push_back('_');
        }
        if (out.empty())
            out = "tex";
        return out;
    }

    bool parsePakPtxEntries(const std::filesystem::path &pakPath, std::vector<PakEntry> &outEntries)
    {
        std::error_code ec;
        const uint64_t fileSize = std::filesystem::file_size(pakPath, ec);
        if (ec || fileSize < 0x60u)
            return false;

        std::ifstream f(pakPath, std::ios::binary);
        if (!f)
            return false;

        uint8_t hdr20[20]{};
        f.read(reinterpret_cast<char *>(hdr20), sizeof(hdr20));
        if (!f || std::memcmp(hdr20, "PAK ", 4) != 0)
            return false;

        const uint32_t rootLen = readU32LE(hdr20, 16u);
        if (20ull + rootLen + 16ull > fileSize)
            return false;

        f.seekg(static_cast<std::streamoff>(20u + rootLen), std::ios::beg);
        uint8_t firstEntry[16]{};
        f.read(reinterpret_cast<char *>(firstEntry), sizeof(firstEntry));
        if (!f)
            return false;

        const uint32_t firstOff = readU32LE(firstEntry, 4u);
        if (firstOff <= 20u + rootLen || firstOff > fileSize)
            return false;

        std::vector<uint8_t> raw(firstOff);
        f.seekg(0, std::ios::beg);
        f.read(reinterpret_cast<char *>(raw.data()), static_cast<std::streamsize>(firstOff));
        if (!f)
            return false;

        struct RawEntry
        {
            uint32_t soff;
            uint32_t off;
            uint32_t sz1;
        };
        std::vector<RawEntry> rawEntries;
        size_t pos = 20u + rootLen;
        while (pos + 16u <= raw.size())
        {
            const uint32_t soff = readU32LE(raw.data(), pos + 0u);
            const uint32_t off = readU32LE(raw.data(), pos + 4u);
            const uint32_t sz1 = readU32LE(raw.data(), pos + 8u);
            if (off == 0u || off >= fileSize || (off & 0x7FFu) != 0u)
                break;
            rawEntries.push_back({soff, off, sz1});
            pos += 16u;
        }

        const size_t strBase = pos;
        for (const RawEntry &e : rawEntries)
        {
            const size_t p = strBase + e.soff;
            if (p >= raw.size())
                continue;
            std::string name;
            for (size_t i = p; i < raw.size(); ++i)
            {
                const uint8_t decoded = raw[i] ^ 0xB5u;
                if (decoded == 0u)
                    break;
                name.push_back(static_cast<char>(decoded));
            }
            if (endsWithInsensitive(name, ".ps2_ptx_main") &&
                static_cast<uint64_t>(e.off) + e.sz1 <= fileSize)
            {
                outEntries.push_back({std::move(name), e.off, e.sz1});
            }
        }
        return true;
    }

    constexpr uint32_t kLocalVramBytes = 512u * 1024u;
    constexpr uint32_t kLocalVramMask32 = kLocalVramBytes - 4u;
    constexpr uint32_t kLocalVramMask16 = kLocalVramBytes - 2u;
    constexpr uint32_t kLocalVramMask8 = kLocalVramBytes - 1u;

    inline uint32_t addrCT32(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        const uint32_t effBw = std::max<uint32_t>(1u, bw);
        const uint32_t page = (bp >> 5u) + (y >> 5u) * effBw + (x >> 6u);
        const uint32_t blockId = (bp & 0x1Fu) + GSPSMCT32::blockTable32[(y >> 3u) & 3u][(x >> 3u) & 7u];
        return ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                static_cast<uint32_t>(GSPSMCT32::columnTable32[y & 7u][x & 7u]) * 4u) &
               kLocalVramMask32;
    }

    inline uint32_t addrCT16(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, bool c16s)
    {
        const uint32_t effBw = std::max<uint32_t>(1u, bw);
        const uint32_t page = (bp >> 5u) + (y >> 6u) * effBw + (x >> 6u);
        const auto &bTable = c16s ? GSPSMCT16::blockTable16S : GSPSMCT16::blockTable16;
        const uint32_t blockId = (bp & 0x1Fu) + bTable[(y >> 3u) & 7u][(x >> 4u) & 3u];
        const uint32_t colOff = ((y >> 1u) & 3u) * 64u;
        return ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                colOff + static_cast<uint32_t>(GSPSMCT16::columnTable16[y & 1u][x & 0x0Fu]) * 2u) &
               kLocalVramMask16;
    }

    inline uint32_t addrT8(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, bw >> 1u);
        const uint32_t page = (bp >> 5u) + (y >> 6u) * pagesPerRow + (x >> 7u);
        const uint32_t blockId = (bp & 0x1Fu) + GSPSMT8::blockTable8[(y >> 4u) & 3u][(x >> 4u) & 7u];
        return ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                static_cast<uint32_t>(GSPSMT8::columnTable8[y & 0x0Fu][x & 0x0Fu])) &
               kLocalVramMask8;
    }

    inline uint32_t nibbleAddrT4(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, bw >> 1u);
        const uint32_t page = (bp >> 5u) + (y >> 7u) * pagesPerRow + (x >> 7u);
        const uint32_t blockId = (bp & 0x1Fu) + GSPSMT4::blockTable4[(y >> 4u) & 7u][(x >> 5u) & 3u];
        return (page << 14u) + ((blockId >> 5u) << 14u) + (blockId & 0x1Fu) * 512u +
               static_cast<uint32_t>(GSPSMT4::columnTable4[y & 0x0Fu][x & 0x1Fu]);
    }

    inline uint32_t rgba5551To8888(uint16_t raw)
    {
        const uint32_t r = static_cast<uint32_t>(raw & 0x1Fu) << 3u;
        const uint32_t g = static_cast<uint32_t>((raw >> 5u) & 0x1Fu) << 3u;
        const uint32_t b = static_cast<uint32_t>((raw >> 10u) & 0x1Fu) << 3u;
        const uint32_t a = (raw & 0x8000u) ? 0x80u : 0x00u;
        return r | (g << 8u) | (b << 16u) | (a << 24u);
    }

    bool decodePtxToRawRgba(const std::vector<uint8_t> &d,
                            std::vector<uint8_t> &localVram,
                            uint32_t &outW,
                            uint32_t &outH,
                            std::vector<uint32_t> &outRawRgba)
    {
        if (d.size() < 0x80u)
            return false;

        const uint32_t hdr = readU32LE(d.data(), 0x14u);
        const uint32_t w = readU16LE(d.data(), 0x18u);
        const uint32_t h = readU16LE(d.data(), 0x1Au);
        const uint8_t psm = d[0x26u];
        if (w == 0u || h == 0u || w > 2048u || h > 2048u)
            return false;
        if (hdr + 0x50u > d.size())
            return false;

        const uint8_t tbw = d[hdr + 0x36u];
        const uint16_t tbpOff = readU16LE(d.data(), hdr + 0x46u);
        const uint8_t clutPageOff = d[hdr + 0x2Du];
        const uint8_t clutBlockOff = d[hdr + 0x2Eu];
        const uint32_t pktBase = readU32LE(d.data(), hdr + 0x14u);
        const uint16_t endOff = readU16LE(d.data(), hdr + 0x42u);
        const uint16_t clutOff = readU16LE(d.data(), hdr + 0x44u);

        if (pktBase + endOff > d.size() || endOff < 128u || (endOff % 128u) != 0u)
            return false;

        std::fill(localVram.begin(), localVram.end(), 0u);
        const uint32_t numPkts = endOff / 128u;
        const uint32_t pixelDataBase = pktBase + endOff;
        size_t dataOff = pixelDataBase;
        uint8_t clutDpsm = GS_PSM_CT32;
        bool hasClutPacket = false;

        for (uint32_t m = 0u; m < numPkts; ++m)
        {
            const uint32_t p = pktBase + m * 128u;
            const uint64_t bitblt = readU64LE(d.data(), p + 32u);
            const uint64_t trxpos = readU64LE(d.data(), p + 48u);
            const uint64_t trxreg = readU64LE(d.data(), p + 64u);
            const uint64_t dmaref = readU64LE(d.data(), p + 112u);

            const uint32_t dbw = static_cast<uint32_t>((bitblt >> 48u) & 0x3Fu);
            const uint8_t dpsm = static_cast<uint8_t>((bitblt >> 56u) & 0x3Fu);
            const uint32_t dsax = static_cast<uint32_t>((trxpos >> 32u) & 0x7FFu);
            const uint32_t dsay = static_cast<uint32_t>((trxpos >> 48u) & 0x7FFu);
            const uint32_t rrw = static_cast<uint32_t>(trxreg & 0xFFFu);
            const uint32_t rrh = static_cast<uint32_t>((trxreg >> 32u) & 0xFFFu);
            const uint32_t qwc = static_cast<uint32_t>(dmaref & 0xFFFFu);
            const uint32_t refAddr = static_cast<uint32_t>((dmaref >> 32u) & 0xFFFFFFFFu);

            uint32_t dbp = 0u;
            if (clutOff != endOff && m * 128u == clutOff)
            {
                dbp = static_cast<uint32_t>(clutPageOff) << 5u;
                clutDpsm = dpsm;
                hasClutPacket = true;
            }
            else
            {
                dbp = static_cast<uint32_t>(d[hdr + 0x2Fu + m]) << 5u;
            }

            const size_t srcBytes = static_cast<size_t>(qwc) * 16u;
            const size_t pktSrcOff = (refAddr != 0u) ? (static_cast<size_t>(pixelDataBase) + refAddr) : dataOff;
            if (pktSrcOff + srcBytes > d.size())
                return false;

            const uint8_t *src = d.data() + pktSrcOff;
            dataOff += srcBytes;

            if (dpsm == GS_PSM_CT32 || dpsm == GS_PSM_CT24)
            {
                for (uint32_t y = 0u; y < rrh; ++y)
                {
                    for (uint32_t x = 0u; x < rrw; ++x)
                    {
                        const size_t sOff = (static_cast<size_t>(y) * rrw + x) * 4u;
                        if (sOff + 4u > srcBytes)
                            break;
                        const uint32_t dstAddr = addrCT32(dbp, dbw, dsax + x, dsay + y);
                        std::memcpy(localVram.data() + dstAddr, src + sOff, 4u);
                    }
                }
            }
            else if (dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S)
            {
                const bool c16s = (dpsm == GS_PSM_CT16S);
                for (uint32_t y = 0u; y < rrh; ++y)
                {
                    for (uint32_t x = 0u; x < rrw; ++x)
                    {
                        const size_t sOff = (static_cast<size_t>(y) * rrw + x) * 2u;
                        if (sOff + 2u > srcBytes)
                            break;
                        const uint32_t dstAddr = addrCT16(dbp, dbw, dsax + x, dsay + y, c16s);
                        std::memcpy(localVram.data() + dstAddr, src + sOff, 2u);
                    }
                }
            }
            else if (dpsm == GS_PSM_T8)
            {
                for (uint32_t y = 0u; y < rrh; ++y)
                {
                    for (uint32_t x = 0u; x < rrw; ++x)
                    {
                        const size_t sOff = static_cast<size_t>(y) * rrw + x;
                        if (sOff >= srcBytes)
                            break;
                        localVram[addrT8(dbp, dbw, dsax + x, dsay + y)] = src[sOff];
                    }
                }
            }
            else if (dpsm == GS_PSM_T4)
            {
                for (uint32_t y = 0u; y < rrh; ++y)
                {
                    for (uint32_t x = 0u; x < rrw; ++x)
                    {
                        const size_t pxIdx = static_cast<size_t>(y) * rrw + x;
                        const size_t sOff = pxIdx >> 1u;
                        if (sOff >= srcBytes)
                            break;
                        const uint8_t nib = (src[sOff] >> ((pxIdx & 1u) * 4u)) & 0x0Fu;
                        const uint32_t nAddr = nibbleAddrT4(dbp, dbw, dsax + x, dsay + y);
                        const uint32_t bAddr = (nAddr >> 1u) & kLocalVramMask8;
                        const uint32_t shift = (nAddr & 1u) * 4u;
                        localVram[bAddr] = static_cast<uint8_t>((localVram[bAddr] & ~(0x0Fu << shift)) | (nib << shift));
                    }
                }
            }
        }

        outW = w;
        outH = h;
        outRawRgba.resize(static_cast<size_t>(w) * static_cast<size_t>(h));

        if (psm == GS_PSM_T8 || psm == GS_PSM_T4)
        {
            if (!hasClutPacket)
                return false;

            const bool fourBit = (psm == GS_PSM_T4);
            const uint32_t count = fourBit ? 16u : 256u;
            const uint32_t cbp = static_cast<uint32_t>(clutBlockOff) + (static_cast<uint32_t>(clutPageOff) << 5u);
            std::array<uint32_t, 256> decoded{};

            for (uint32_t i = 0u; i < count; ++i)
            {
                uint32_t cx = 0u;
                uint32_t cy = 0u;
                if (fourBit)
                {
                    cx = i & 7u;
                    cy = i >> 3u;
                }
                else
                {
                    uint32_t si = i;
                    if ((i & 0x18u) == 0x08u)
                        si = i + 8u;
                    else if ((i & 0x18u) == 0x10u)
                        si = i - 8u;
                    cx = si & 0x0Fu;
                    cy = si >> 4u;
                }

                if (clutDpsm == GS_PSM_CT16 || clutDpsm == GS_PSM_CT16S)
                {
                    const uint32_t cAddr = addrCT16(cbp, 1u, cx, cy, clutDpsm == GS_PSM_CT16S);
                    decoded[i] = rgba5551To8888(readU16LE(localVram.data(), cAddr));
                }
                else
                {
                    const uint32_t cAddr = addrCT32(cbp, 1u, cx, cy);
                    uint32_t px = readU32LE(localVram.data(), cAddr);
                    if (clutDpsm == GS_PSM_CT24)
                        px = (px & 0x00FFFFFFu) | 0x80000000u;
                    decoded[i] = px;
                }
            }

            if (psm == GS_PSM_T8)
            {
                for (uint32_t y = 0u; y < h; ++y)
                    for (uint32_t x = 0u; x < w; ++x)
                        outRawRgba[static_cast<size_t>(y) * w + x] = decoded[localVram[addrT8(tbpOff, tbw, x, y)]];
            }
            else
            {
                for (uint32_t y = 0u; y < h; ++y)
                {
                    for (uint32_t x = 0u; x < w; ++x)
                    {
                        const uint32_t nAddr = nibbleAddrT4(tbpOff, tbw, x, y);
                        const uint8_t packed = localVram[(nAddr >> 1u) & kLocalVramMask8];
                        const uint8_t idx = (packed >> ((nAddr & 1u) * 4u)) & 0x0Fu;
                        outRawRgba[static_cast<size_t>(y) * w + x] = decoded[idx];
                    }
                }
            }
        }
        else if (psm == GS_PSM_CT32 || psm == GS_PSM_CT24)
        {
            for (uint32_t y = 0u; y < h; ++y)
            {
                for (uint32_t x = 0u; x < w; ++x)
                {
                    uint32_t px = readU32LE(localVram.data(), addrCT32(tbpOff, tbw, x, y));
                    if (psm == GS_PSM_CT24)
                        px = (px & 0x00FFFFFFu) | 0x80000000u;
                    outRawRgba[static_cast<size_t>(y) * w + x] = px;
                }
            }
        }
        else if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
        {
            const bool c16s = (psm == GS_PSM_CT16S);
            for (uint32_t y = 0u; y < h; ++y)
                for (uint32_t x = 0u; x < w; ++x)
                    outRawRgba[static_cast<size_t>(y) * w + x] = rgba5551To8888(readU16LE(localVram.data(), addrCT16(tbpOff, tbw, x, y, c16s)));
        }
        else
        {
            return false;
        }

        return true;
    }
} // namespace

int msaeDumpAllTexturesFromPaks(const std::filesystem::path &gameDataDir,
                                const std::filesystem::path &outDir)
{
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    if (ec)
    {
        std::fprintf(stderr, "DUMP_ERROR cannot create output dir: %s\n", outDir.string().c_str());
        return 1;
    }

    struct PakSource
    {
        std::filesystem::path pakPath;
        std::vector<PakEntry> entries;
    };

    std::vector<PakSource> paks;
    uint32_t totalEntries = 0u;
    for (const char *pakName : {"FE.PAK", "MAIN.PAK"})
    {
        const std::filesystem::path p = gameDataDir / pakName;
        if (!std::filesystem::exists(p, ec))
            continue;
        PakSource src{p, {}};
        if (parsePakPtxEntries(p, src.entries))
        {
            totalEntries += static_cast<uint32_t>(src.entries.size());
            paks.push_back(std::move(src));
        }
    }

    if (totalEntries == 0u)
    {
        std::fprintf(stderr, "DUMP_ERROR no .PS2_PTX_MAIN textures found in %s\n", gameDataDir.string().c_str());
        return 1;
    }

    std::vector<uint8_t> localVram(kLocalVramBytes, 0u);
    std::vector<uint8_t> fileBuf;
    std::vector<uint32_t> rawRgba;
    std::vector<uint8_t> pngRgba;
    std::unordered_set<uint64_t> seenHashes;

    uint32_t processed = 0u;
    uint32_t dumped = 0u;
    uint32_t skipped = 0u;

    for (const PakSource &src : paks)
    {
        std::ifstream f(src.pakPath, std::ios::binary);
        if (!f)
            continue;

        for (const PakEntry &e : src.entries)
        {
            ++processed;
            fileBuf.resize(e.size);
            f.seekg(static_cast<std::streamoff>(e.offset), std::ios::beg);
            f.read(reinterpret_cast<char *>(fileBuf.data()), static_cast<std::streamsize>(e.size));

            uint32_t w = 0u, h = 0u;
            if (!f || !decodePtxToRawRgba(fileBuf, localVram, w, h, rawRgba))
            {
                ++skipped;
            }
            else
            {
                const uint64_t texHash = gs_tex_replace::hashPs2RgbaPixels(w, h, rawRgba.data());
                if (seenHashes.insert(texHash).second)
                {
                    const size_t pxCount = static_cast<size_t>(w) * static_cast<size_t>(h);
                    pngRgba.resize(pxCount * 4u);
                    std::memcpy(pngRgba.data(), rawRgba.data(), pxCount * 4u);
                    for (size_t i = 0u; i < pxCount; ++i)
                        pngRgba[i * 4u + 3u] = gs_tex_replace::ps2AlphaToPngAlpha(pngRgba[i * 4u + 3u]);

                    Image img{};
                    img.data = pngRgba.data();
                    img.width = static_cast<int>(w);
                    img.height = static_cast<int>(h);
                    img.mipmaps = 1;
                    img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;

                    const std::string outName =
                        gs_tex_replace::formatTexHashHex(texHash) + "_" + sanitizeStem(e.name) + ".png";
                    const std::filesystem::path outPath = outDir / outName;
                    if (ExportImage(img, outPath.string().c_str()))
                        ++dumped;
                    else
                        ++skipped;
                }
            }

            if ((processed % 25u) == 0u || processed == totalEntries)
            {
                std::printf("DUMP_PROGRESS %u %u %u\n", processed, totalEntries, dumped);
                std::fflush(stdout);
            }
        }
    }

    std::printf("DUMP_DONE dumped=%u total=%u skipped=%u\n", dumped, totalEntries, skipped);
    std::fflush(stdout);
    return 0;
}
