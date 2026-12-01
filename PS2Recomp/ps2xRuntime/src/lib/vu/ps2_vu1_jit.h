#pragma once

#include <cstdint>

class VU1Interpreter;
struct VU1State;

struct alignas(16) Vu1JitConsts
{
    uint32_t absMask[4] = {0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu};
    float scaleItof4[4] = {1.0f / 16.0f, 1.0f / 16.0f, 1.0f / 16.0f, 1.0f / 16.0f};
    float scaleItof12[4] = {1.0f / 4096.0f, 1.0f / 4096.0f, 1.0f / 4096.0f, 1.0f / 4096.0f};
    float scaleItof15[4] = {1.0f / 32768.0f, 1.0f / 32768.0f, 1.0f / 32768.0f, 1.0f / 32768.0f};
    float scaleFtoi4[4] = {16.0f, 16.0f, 16.0f, 16.0f};
    float scaleFtoi12[4] = {4096.0f, 4096.0f, 4096.0f, 4096.0f};
    float scaleFtoi15[4] = {32768.0f, 32768.0f, 32768.0f, 32768.0f};
    uint32_t onesW[4] = {0u, 0u, 0u, 0x3F800000u};
    uint32_t fltMax[4] = {0x7F7FFFFFu, 0x7F7FFFFFu, 0x7F7FFFFFu, 0x7F7FFFFFu};
    uint32_t negFltMax[4] = {0xFF7FFFFFu, 0xFF7FFFFFu, 0xFF7FFFFFu, 0xFF7FFFFFu};
};

struct Vu1JitContext
{
    VU1Interpreter *interp = nullptr;
    VU1State *state = nullptr;
    uint8_t *vuData = nullptr;
    uint32_t dataSize = 0;
    void (*execUpper)(VU1Interpreter *, uint32_t upper) = nullptr;
    void (*execLower)(VU1Interpreter *, uint32_t lower, uint32_t upper) = nullptr;
    void (*fastXgkick)(VU1Interpreter *interp, uint32_t qwordAddr) = nullptr;
    bool *stopRequested = nullptr;
    int32_t *viBranchBackupValue = nullptr;
    uint8_t *viBranchBackupReg = nullptr;
    bool *viBranchBackupValid = nullptr;
    uint64_t cyclesExecuted = 0;
    Vu1JitConsts consts{};
};

bool tryRunVu1Jit(Vu1JitContext &ctx,
                  const uint8_t *vuCode,
                  uint32_t codeSize,
                  uint64_t generation,
                  uint32_t maxCycles,
                  bool &programEnded);
