#pragma once

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>

namespace gs_tex_replace
{
    inline uint64_t hashPs2RgbaPixels(uint32_t w, uint32_t h, const uint32_t *rgbaPixels)
    {
        uint64_t hash = 0xcbf29ce484222325ull;
        auto mixByte = [&hash](uint8_t b)
        {
            hash ^= static_cast<uint64_t>(b);
            hash *= 0x100000001b3ull;
        };
        for (uint32_t i = 0u; i < 4u; ++i)
            mixByte(static_cast<uint8_t>((w >> (i * 8u)) & 0xFFu));
        for (uint32_t i = 0u; i < 4u; ++i)
            mixByte(static_cast<uint8_t>((h >> (i * 8u)) & 0xFFu));

        if (!rgbaPixels || w == 0u || h == 0u)
            return hash;

        const uint8_t *bytes = reinterpret_cast<const uint8_t *>(rgbaPixels);
        const size_t totalBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        for (size_t i = 0u; i < totalBytes; ++i)
        {
            hash ^= static_cast<uint64_t>(bytes[i]);
            hash *= 0x100000001b3ull;
        }
        return hash;
    }

    inline uint8_t ps2AlphaToPngAlpha(uint8_t a)
    {
        if (a >= 128u)
            return 255u;
        return static_cast<uint8_t>((static_cast<uint32_t>(a) * 255u + 64u) / 128u);
    }

    inline uint8_t pngAlphaToPs2Alpha(uint8_t a)
    {
        return static_cast<uint8_t>((static_cast<uint32_t>(a) * 128u + 127u) / 255u);
    }

    inline std::string formatTexHashHex(uint64_t hash)
    {
        char buf[17];
        std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(hash));
        return std::string(buf);
    }

    inline bool parseReplacementTexHash(const std::string &stem, uint64_t &outHash)
    {
        if (stem.size() < 16u)
            return false;
        if (stem.size() > 16u && stem[16] != '_' && stem[16] != '-')
            return false;

        uint64_t val = 0ull;
        for (size_t i = 0u; i < 16u; ++i)
        {
            const unsigned char c = static_cast<unsigned char>(stem[i]);
            uint64_t nib = 0ull;
            if (c >= '0' && c <= '9')
                nib = static_cast<uint64_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                nib = static_cast<uint64_t>(10 + (c - 'a'));
            else if (c >= 'A' && c <= 'F')
                nib = static_cast<uint64_t>(10 + (c - 'A'));
            else
                return false;
            val = (val << 4u) | nib;
        }
        outHash = val;
        return true;
    }
} // namespace gs_tex_replace
