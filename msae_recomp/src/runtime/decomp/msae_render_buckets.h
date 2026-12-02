#pragma once

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::buckets
{
    bool isEnabled();

    // Pure math / encoding helpers (unit-testable without full PS2Runtime).
    uint64_t encodeGsTex0(uint16_t basePage,
                          uint16_t tbpOffset,
                          uint8_t tbw,
                          uint8_t psm,
                          uint8_t tw,
                          uint8_t th,
                          uint8_t tcc,
                          uint8_t tfx,
                          bool hasClut,
                          uint8_t clutPageOff,
                          uint8_t clutBlockOff);

    uint64_t applyGsTex0Override(uint64_t tex0, uint64_t gsState458);

    uint32_t encodeVif1UnpackHeader(uint32_t qwordCount, uint32_t vuDestAddr);

    // Native bucket sorters matching guest qsort comparators (0x23E0A8, 0x23E0D8, 0x23E118).
    void sortBucketMaterialDesc(uint32_t *items, const uint32_t *keys, uint32_t count);
    void sortBucketCamDistDesc(uint32_t *items, const float *camDists, uint32_t count);
    void sortBucketCamDistAsc(uint32_t *items, const float *camDists, uint32_t count);

    // Register render-bucket and GS/VIF1 packet hooks when MSAE_DECOMP_BUCKETS (or MSAE_DECOMP_ALL) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::buckets
