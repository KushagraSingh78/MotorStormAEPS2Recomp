#pragma once

// Strict 1:1 C++ decompilation of MotorStorm: Arctic Edge (SCES_555.73)
// Sound Bank Uploader & Sample/Voice/Stream Table Allocators (A6):
//   - 0x23FAA0 (body 0x23FAE0..0x23FBC0): Core 0 sound-bank SPU2 DMA uploader
//   - 0x23FBE8: Sample table free-slot scanner (0x330628 / 0x33062C)
//   - 0x23FC38: Voice pool free-slot scanner   (0x330638 / 0x33063C, stride 0x40)
//   - 0x23FC90: Stream pool free-slot scanner  (0x330648 / 0x33064C, stride 0x20)
//
// Gated behind MSAE_DECOMP_SOUNDBANK=1 (or MSAE_DECOMP_ALL=1).

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::soundbank
{
    constexpr uint32_t kCore0SpuMaxEndAddr = 0x001F521Fu; // Core 0 Hall reverb ESA is 0x1F5220

    bool isEnabled();
    void installHooks(PS2Runtime &runtime);

    // Pure helpers (unit-testable, exact 1:1 parity with SCES_555.73).
    bool exceedsCore0SpuBudget(uint32_t spuStartAddr, uint32_t sizeBytes, uint32_t &outEndAddr);
    int32_t findFreeSampleSlot(const uint8_t *rdram, uint32_t tableBase, uint32_t slotCount);
    int32_t findFreeVoiceSlot(const uint8_t *rdram, uint32_t tableBase, uint32_t slotCount);
    int32_t findFreeStreamSlot(const uint8_t *rdram, uint32_t tableBase, uint32_t slotCount);
} // namespace msae::decomp::soundbank
