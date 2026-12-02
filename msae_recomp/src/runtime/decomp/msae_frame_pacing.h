#pragma once

// Strict 1:1 C++ decompilation of MotorStorm: Arctic Edge (SCES_555.73)
// Frame Sync & Double-Buffer Present (G7):
//   - 0x2841E0: Alarm wakeup callback (iWakeupThread(threadId))
//   - 0x284208: HSync alarm sleep helper (GetThreadId + SetAlarm + SleepThread)
//   - 0x249B80: Frame sync, DMA1/DMA2 wait, GS/GIF flush & double-buffer flip
//
// Preserves MSAE_TARGET_FPS, MSAE_MAX_FPS (via SetAlarm -> EeScheduler),
// and MSAE_ASYNC_VIF1=1 (via memory().read32(0x10009000/0x1000A000) + yieldGuestPoll).
//
// Gated behind MSAE_DECOMP_FRAMEPACING=1 (or MSAE_DECOMP_ALL=1).

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::framepacing
{
    bool isEnabled();
    void installHooks(PS2Runtime &runtime);

    // Pure helpers (unit-testable, exact 1:1 parity with SCES_555.73).
    uint32_t computeAlarmHsyncTicks(uint32_t rawTicks);
    uint32_t computeDmaBufferAvailBytes(uint32_t baseAddr, uint32_t curAddr, uint32_t capBytes);
    uint32_t flipDoubleBufferIndex(uint32_t currentIdx);
} // namespace msae::decomp::framepacing
