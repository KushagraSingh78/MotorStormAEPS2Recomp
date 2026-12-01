#include "runtime/ps2_pad.h"
#include "ps2_pad_host.h"
#include "ps2_host_backend.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_R3 = 0x0004u;
    constexpr uint16_t PAD_L3 = 0x0002u;
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L2 = 0x0100u;

    uint8_t raylibAxisByte(float v)
    {
        v = std::clamp(v, -1.0f, 1.0f);
        if (std::fabs(v) < 0.12f)
            return kPadStickCenter;
        return static_cast<uint8_t>(std::clamp<long>(std::lround((v + 1.0f) * 127.5f), 0L, 255L));
    }
}

bool PSPadBackend::readState(int port, int slot, uint8_t *data, size_t size)
{
    if (!data || size < 32 || slot != 0 || port < 0 || port > 1)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;

    uint16_t btns = 0xFFFFu;
    uint8_t lx = kPadStickCenter;
    uint8_t ly = kPadStickCenter;
    uint8_t rx = kPadStickCenter;
    uint8_t ry = kPadStickCenter;
    uint8_t l2Pressure = 0u;
    uint8_t r2Pressure = 0u;

    auto clearBit = [&btns](uint16_t mask)
    { btns = static_cast<uint16_t>(btns & ~mask); };

    ps2_pad_host::HostPadState hostState{};
    if (ps2_pad_host::readController(port, hostState) && hostState.connected)
    {
        btns = hostState.buttons;
        rx = hostState.rx;
        ry = hostState.ry;
        lx = hostState.lx;
        ly = hostState.ly;
        l2Pressure = hostState.l2Pressure;
        r2Pressure = hostState.r2Pressure;
    }
    else if (IsWindowReady() && IsGamepadAvailable(port))
    {
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_LEFT_FACE_UP))
            clearBit(PAD_UP);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_LEFT_FACE_DOWN))
            clearBit(PAD_DOWN);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_LEFT_FACE_LEFT))
            clearBit(PAD_LEFT);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_LEFT_FACE_RIGHT))
            clearBit(PAD_RIGHT);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_RIGHT_FACE_DOWN))
            clearBit(PAD_CROSS);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT))
            clearBit(PAD_CIRCLE);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_RIGHT_FACE_LEFT))
            clearBit(PAD_SQUARE);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_RIGHT_FACE_UP))
            clearBit(PAD_TRIANGLE);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_LEFT_TRIGGER_1))
            clearBit(PAD_L1);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_RIGHT_TRIGGER_1))
            clearBit(PAD_R1);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_LEFT_TRIGGER_2))
        {
            clearBit(PAD_L2);
            const float a = GetGamepadAxisMovement(port, GAMEPAD_AXIS_LEFT_TRIGGER);
            l2Pressure = (a > -0.95f) ? static_cast<uint8_t>(std::clamp<long>(std::lround((a + 1.0f) * 127.5f), 48L, 255L)) : 255u;
        }
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_RIGHT_TRIGGER_2))
        {
            clearBit(PAD_R2);
            const float a = GetGamepadAxisMovement(port, GAMEPAD_AXIS_RIGHT_TRIGGER);
            r2Pressure = (a > -0.95f) ? static_cast<uint8_t>(std::clamp<long>(std::lround((a + 1.0f) * 127.5f), 48L, 255L)) : 255u;
        }
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_MIDDLE_RIGHT))
            clearBit(PAD_START);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_MIDDLE_LEFT))
            clearBit(PAD_SELECT);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_LEFT_THUMB))
            clearBit(PAD_L3);
        if (IsGamepadButtonDown(port, GAMEPAD_BUTTON_RIGHT_THUMB))
            clearBit(PAD_R3);

        lx = raylibAxisByte(GetGamepadAxisMovement(port, GAMEPAD_AXIS_LEFT_X));
        ly = raylibAxisByte(GetGamepadAxisMovement(port, GAMEPAD_AXIS_LEFT_Y));
        rx = raylibAxisByte(GetGamepadAxisMovement(port, GAMEPAD_AXIS_RIGHT_X));
        ry = raylibAxisByte(GetGamepadAxisMovement(port, GAMEPAD_AXIS_RIGHT_Y));
    }

    // Always allow keyboard on port 0 alongside any active controller.
    if (port == 0 && IsWindowReady())
    {
        if (IsKeyDown(KEY_UP) || IsKeyDown(KEY_W))
            clearBit(PAD_UP);
        if (IsKeyDown(KEY_DOWN) || IsKeyDown(KEY_S))
            clearBit(PAD_DOWN);
        if (IsKeyDown(KEY_LEFT) || IsKeyDown(KEY_A))
            clearBit(PAD_LEFT);
        if (IsKeyDown(KEY_RIGHT) || IsKeyDown(KEY_D))
            clearBit(PAD_RIGHT);
        if (IsKeyDown(KEY_X) || IsKeyDown(KEY_SPACE))
            clearBit(PAD_CROSS);
        if (IsKeyDown(KEY_C) || IsKeyDown(KEY_ESCAPE))
            clearBit(PAD_CIRCLE);
        if (IsKeyDown(KEY_Z) || IsKeyDown(KEY_KP_0))
            clearBit(PAD_SQUARE);
        if (IsKeyDown(KEY_V) || IsKeyDown(KEY_KP_1))
            clearBit(PAD_TRIANGLE);
        if (IsKeyDown(KEY_Q))
            clearBit(PAD_L1);
        if (IsKeyDown(KEY_E))
            clearBit(PAD_R1);
        if (IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_ONE))
        {
            clearBit(PAD_L2);
            l2Pressure = 255u;
        }
        if (IsKeyDown(KEY_RIGHT_SHIFT) || IsKeyDown(KEY_THREE))
        {
            clearBit(PAD_R2);
            r2Pressure = 255u;
        }
        if (IsKeyDown(KEY_ENTER))
            clearBit(PAD_START);
        if (IsKeyDown(KEY_TAB))
            clearBit(PAD_SELECT);
    }

    data[2] = static_cast<uint8_t>(btns & 0xFFu);
    data[3] = static_cast<uint8_t>((btns >> 8u) & 0xFFu);
    data[4] = rx;
    data[5] = ry;
    data[6] = lx;
    data[7] = ly;

    auto digitalPressure = [btns](uint16_t mask) -> uint8_t
    { return ((btns & mask) == 0u) ? 0xFFu : 0u; };

    data[8] = digitalPressure(PAD_RIGHT);
    data[9] = digitalPressure(PAD_LEFT);
    data[10] = digitalPressure(PAD_UP);
    data[11] = digitalPressure(PAD_DOWN);
    data[12] = digitalPressure(PAD_TRIANGLE);
    data[13] = digitalPressure(PAD_CIRCLE);
    data[14] = digitalPressure(PAD_CROSS);
    data[15] = digitalPressure(PAD_SQUARE);
    data[16] = digitalPressure(PAD_L1);
    data[17] = digitalPressure(PAD_R1);
    data[18] = (l2Pressure > 0u) ? l2Pressure : digitalPressure(PAD_L2);
    data[19] = (r2Pressure > 0u) ? r2Pressure : digitalPressure(PAD_R2);
    return true;
}
