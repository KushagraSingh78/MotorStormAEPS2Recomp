#include "Common.h"
#include "Pad.h"
#include "../../ps2_pad_host.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <fstream>

namespace ps2_stubs
{
    void padReplayTick(int port);

    namespace
    {
        constexpr uint8_t kPadModeDigital = 0x41;
        constexpr uint8_t kPadModeDualShock = 0x73;
        constexpr uint8_t kPadModeDualShockPressure = 0x79;
        constexpr uint8_t kPadAnalogCenter = 0x80;
        constexpr int32_t kPadTypeDigital = 4;
        constexpr int32_t kPadTypeDualShock = 7;
        constexpr int32_t kPadStateDisconnected = 0;
        constexpr int32_t kPadStateExecCmd = 5;
        constexpr int32_t kPadStateStable = 6;
        constexpr size_t kPadPortCount = 2;
        constexpr size_t kPadSlotCount = 1;

        constexpr uint16_t kPadBtnSelect = 1u << 0;
        constexpr uint16_t kPadBtnL3 = 1u << 1;
        constexpr uint16_t kPadBtnR3 = 1u << 2;
        constexpr uint16_t kPadBtnStart = 1u << 3;
        constexpr uint16_t kPadBtnUp = 1u << 4;
        constexpr uint16_t kPadBtnRight = 1u << 5;
        constexpr uint16_t kPadBtnDown = 1u << 6;
        constexpr uint16_t kPadBtnLeft = 1u << 7;
        constexpr uint16_t kPadBtnL2 = 1u << 8;
        constexpr uint16_t kPadBtnR2 = 1u << 9;
        constexpr uint16_t kPadBtnL1 = 1u << 10;
        constexpr uint16_t kPadBtnR1 = 1u << 11;
        constexpr uint16_t kPadBtnTriangle = 1u << 12;
        constexpr uint16_t kPadBtnCircle = 1u << 13;
        constexpr uint16_t kPadBtnCross = 1u << 14;
        constexpr uint16_t kPadBtnSquare = 1u << 15;

        struct PadInputState
        {
            uint16_t buttons = 0xFFFF; // active-low
            uint8_t rx = kPadAnalogCenter;
            uint8_t ry = kPadAnalogCenter;
            uint8_t lx = kPadAnalogCenter;
            uint8_t ly = kPadAnalogCenter;
            uint8_t pressure[12]{};
            bool hasAnalogPressure = false;
        };

        struct PadPortState
        {
            bool open = false;
            bool analogMode = false;  // real pads power up DIGITAL (CURID=4, mode 0x41)
            bool pressureEnabled = false;
            bool lastUsedOverride = false;
            bool lastUsedBackend = false;
            bool lastReadOk = false;
            uint16_t buttonMask = 0xFFFFu;
            uint32_t dmaAddr = 0u;
            uint32_t reqState = 0u;
            uint32_t transientState = 0u;
            uint8_t actAlign[6]{0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
            uint8_t actDirect[6]{};
            uint8_t lastRumbleSmall = 0u;
            uint8_t lastRumbleLarge = 0u;
            bool hasLoggedInputInit = false;
            uint16_t loggedButtons = 0xFFFFu;
            uint8_t loggedLx = kPadAnalogCenter;
            uint8_t loggedLy = kPadAnalogCenter;
            uint8_t loggedRx = kPadAnalogCenter;
            uint8_t loggedRy = kPadAnalogCenter;
            uint8_t loggedL2 = 0u;
            uint8_t loggedR2 = 0u;
            std::chrono::steady_clock::time_point lastAnalogLogTime{};
            PadInputState lastInput{};
            uint8_t lastData[32]{};
            uint32_t readCount = 0u;
            uint32_t lastReadDataAddr = 0u;
        };

        bool padLogEnabled()
        {
            static const bool enabled = (std::getenv("MSAE_PAD_LOG") != nullptr);
            return enabled;
        }

        bool inputLogEnabled()
        {
            static const bool enabled = (std::getenv("MSAE_INPUT_LOG") != nullptr);
            return enabled;
        }

        std::string formatButtonMask(uint16_t pressedMask)
        {
            struct BtnName
            {
                uint16_t mask;
                const char *name;
            };
            static constexpr BtnName kNames[] = {
                {kPadBtnCross, "CROSS"},
                {kPadBtnCircle, "CIRCLE"},
                {kPadBtnSquare, "SQUARE"},
                {kPadBtnTriangle, "TRIANGLE"},
                {kPadBtnUp, "UP"},
                {kPadBtnDown, "DOWN"},
                {kPadBtnLeft, "LEFT"},
                {kPadBtnRight, "RIGHT"},
                {kPadBtnL1, "L1"},
                {kPadBtnR1, "R1"},
                {kPadBtnL2, "L2"},
                {kPadBtnR2, "R2"},
                {kPadBtnL3, "L3"},
                {kPadBtnR3, "R3"},
                {kPadBtnStart, "START"},
                {kPadBtnSelect, "SELECT"},
            };
            std::string out;
            for (const BtnName &entry : kNames)
            {
                if ((pressedMask & entry.mask) != 0u)
                {
                    if (!out.empty())
                        out += ',';
                    out += entry.name;
                }
            }
            return out.empty() ? std::string("NONE") : out;
        }

        std::mutex g_padOverrideMutex;
        std::mutex g_padStateMutex;
        bool g_padOverrideEnabled = false;
        PadInputState g_padOverrideState{};
        PadPortState g_padPorts[kPadPortCount]{};
        int g_padReadLogCount = 0;

        uint8_t axisToByte(float axis)
        {
            axis = std::clamp(axis, -1.0f, 1.0f);
            const float mapped = (axis + 1.0f) * 127.5f;
            return static_cast<uint8_t>(std::lround(mapped));
        }

        void setButton(PadInputState &state, uint16_t mask, bool pressed)
        {
            if (pressed)
            {
                state.buttons = static_cast<uint16_t>(state.buttons & ~mask);
            }
        }

        int findFirstGamepad()
        {
            for (int i = 0; i < 4; ++i)
            {
                if (IsGamepadAvailable(i))
                {
                    return i;
                }
            }
            return -1;
        }

        void applyGamepadState(PadInputState &state)
        {
            if (!IsWindowReady())
            {
                return;
            }

            const int gamepad = findFirstGamepad();
            if (gamepad < 0)
            {
                return;
            }

            // Raylib mapping (PS2 -> raylib buttons/axes):
            // D-Pad -> LEFT_FACE_*, Cross/Circle/Square/Triangle -> RIGHT_FACE_*
            // L1/R1 -> TRIGGER_1, L2/R2 -> TRIGGER_2, L3/R3 -> THUMB
            // Select/Start -> MIDDLE_LEFT/MIDDLE_RIGHT
            state.lx = axisToByte(GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_X));
            state.ly = axisToByte(GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_Y));
            state.rx = axisToByte(GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_X));
            state.ry = axisToByte(GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_Y));

            setButton(state, kPadBtnUp, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_FACE_UP));
            setButton(state, kPadBtnDown, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_FACE_DOWN));
            setButton(state, kPadBtnLeft, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_FACE_LEFT));
            setButton(state, kPadBtnRight, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT));

            setButton(state, kPadBtnCross, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_FACE_DOWN));
            setButton(state, kPadBtnCircle, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT));
            setButton(state, kPadBtnSquare, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_FACE_LEFT));
            setButton(state, kPadBtnTriangle, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_FACE_UP));

            setButton(state, kPadBtnL1, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_1));
            setButton(state, kPadBtnR1, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_1));
            setButton(state, kPadBtnL2, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_2));
            setButton(state, kPadBtnR2, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_2));

            setButton(state, kPadBtnL3, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_THUMB));
            setButton(state, kPadBtnR3, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_THUMB));

            setButton(state, kPadBtnSelect, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_MIDDLE_LEFT));
            setButton(state, kPadBtnStart, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_MIDDLE_RIGHT));
        }

        void applyKeyboardState(PadInputState &state, bool allowAnalog)
        {
            if (!IsWindowReady())
            {
                return;
            }

            // Keyboard mapping (PS2 -> keys):
            // D-Pad: arrows, Square/Cross/Circle/Triangle: Z/X/C/V
            // L1/R1: Q/E, L2/R2: 1/3, Start/Select: Enter/RightShift
            // L3/R3: LeftCtrl/RightCtrl, Analog left: WASD
            setButton(state, kPadBtnUp, IsKeyDown(KEY_UP));
            setButton(state, kPadBtnDown, IsKeyDown(KEY_DOWN));
            setButton(state, kPadBtnLeft, IsKeyDown(KEY_LEFT));
            setButton(state, kPadBtnRight, IsKeyDown(KEY_RIGHT));

            setButton(state, kPadBtnSquare, IsKeyDown(KEY_Z));
            setButton(state, kPadBtnCross, IsKeyDown(KEY_X));
            setButton(state, kPadBtnCircle, IsKeyDown(KEY_C));
            setButton(state, kPadBtnTriangle, IsKeyDown(KEY_V));

            setButton(state, kPadBtnL1, IsKeyDown(KEY_Q));
            setButton(state, kPadBtnR1, IsKeyDown(KEY_E));
            setButton(state, kPadBtnL2, IsKeyDown(KEY_ONE));
            setButton(state, kPadBtnR2, IsKeyDown(KEY_THREE));

            setButton(state, kPadBtnStart, IsKeyDown(KEY_ENTER));
            setButton(state, kPadBtnSelect, IsKeyDown(KEY_RIGHT_SHIFT));
            setButton(state, kPadBtnL3, IsKeyDown(KEY_LEFT_CONTROL));
            setButton(state, kPadBtnR3, IsKeyDown(KEY_RIGHT_CONTROL));

            if (!allowAnalog)
            {
                return;
            }

            float ax = 0.0f;
            float ay = 0.0f;
            if (IsKeyDown(KEY_D))
                ax += 1.0f;
            if (IsKeyDown(KEY_A))
                ax -= 1.0f;
            if (IsKeyDown(KEY_S))
                ay += 1.0f;
            if (IsKeyDown(KEY_W))
                ay -= 1.0f;

            if (ax != 0.0f || ay != 0.0f)
            {
                state.lx = axisToByte(ax);
                state.ly = axisToByte(ay);
            }
        }

        void resetPadStateLocked()
        {
            for (PadPortState &portState : g_padPorts)
            {
                portState = PadPortState{};
            }
        }

        PadPortState *lookupPadPortStateLocked(int port, int slot)
        {
            if (port < 0 || port >= static_cast<int>(kPadPortCount))
            {
                return nullptr;
            }
            if (slot < 0 || slot >= static_cast<int>(kPadSlotCount))
            {
                return nullptr;
            }
            return &g_padPorts[port];
        }

        void initializePadPortLocked(PadPortState &portState, uint32_t dmaAddr)
        {
            portState.open = true;
            portState.analogMode = false;  // real pads open DIGITAL
            portState.pressureEnabled = false;
            portState.buttonMask = 0xFFFFu;
            portState.dmaAddr = dmaAddr;
            portState.reqState = 0u;
            portState.transientState = 0u;
        }

        void queueExecCmdStateLocked(PadPortState &portState)
        {
            portState.transientState = static_cast<uint32_t>(kPadStateExecCmd);
        }

        uint8_t pressureValue(const PadInputState &state, const PadPortState &portState, uint16_t mask, int pressureIdx)
        {
            if (!portState.pressureEnabled)
            {
                return 0u;
            }
            if ((portState.buttonMask & mask) == 0u)
            {
                return 0u;
            }
            if (state.hasAnalogPressure && pressureIdx >= 0 && pressureIdx < 12)
            {
                return state.pressure[pressureIdx];
            }
            return ((state.buttons & mask) == 0u) ? 0xFFu : 0u;
        }

        void fillPadStatus(uint8_t *data, const PadInputState &state, const PadPortState &portState)
        {
            std::memset(data, 0, 32);
            data[1] = portState.analogMode
                          ? (portState.pressureEnabled ? kPadModeDualShockPressure : kPadModeDualShock)
                          : kPadModeDigital;
            data[2] = static_cast<uint8_t>(state.buttons & 0xFFu);
            data[3] = static_cast<uint8_t>((state.buttons >> 8) & 0xFFu);
            data[4] = state.rx;
            data[5] = state.ry;
            data[6] = state.lx;
            data[7] = state.ly;
            data[8] = pressureValue(state, portState, kPadBtnRight, 0);
            data[9] = pressureValue(state, portState, kPadBtnLeft, 1);
            data[10] = pressureValue(state, portState, kPadBtnUp, 2);
            data[11] = pressureValue(state, portState, kPadBtnDown, 3);
            data[12] = pressureValue(state, portState, kPadBtnTriangle, 4);
            data[13] = pressureValue(state, portState, kPadBtnCircle, 5);
            data[14] = pressureValue(state, portState, kPadBtnCross, 6);
            data[15] = pressureValue(state, portState, kPadBtnSquare, 7);
            data[16] = pressureValue(state, portState, kPadBtnL1, 8);
            data[17] = pressureValue(state, portState, kPadBtnR1, 9);
            data[18] = pressureValue(state, portState, kPadBtnL2, 10);
            data[19] = pressureValue(state, portState, kPadBtnR2, 11);
        }

        bool readPadPortData(int port, int slot, PS2Runtime *runtime, uint8_t *outData, uint32_t dataAddr)
        {
            if (!outData)
            {
                return false;
            }

            PadPortState portState;
            {
                std::lock_guard<std::mutex> lock(g_padStateMutex);
                const PadPortState *sharedPortState = lookupPadPortStateLocked(port, slot);
                if (!sharedPortState || !sharedPortState->open)
                {
                    return false;
                }
                portState = *sharedPortState;
            }

            PadInputState state;
            bool useOverride = false;
            {
                std::lock_guard<std::mutex> lock(g_padOverrideMutex);
                if (g_padOverrideEnabled)
                {
                    state = g_padOverrideState;
                    useOverride = true;
                }
            }

            bool usedBackend = false;
            if (!useOverride)
            {
                uint8_t backendData[32]{};
                if (runtime && runtime->padBackend().readState(port, slot, backendData, sizeof(backendData)))
                {
                    state.buttons = static_cast<uint16_t>(backendData[2] | (backendData[3] << 8));
                    state.rx = backendData[4];
                    state.ry = backendData[5];
                    state.lx = backendData[6];
                    state.ly = backendData[7];
                    std::memcpy(state.pressure, backendData + 8, sizeof(state.pressure));
                    state.hasAnalogPressure = true;
                    usedBackend = true;
                }
                else
                {
                    applyGamepadState(state);
                    applyKeyboardState(state, portState.analogMode);
                }
            }

            padReplayTick(port);
            fillPadStatus(outData, state, portState);

            bool logEdge = false;
            bool logAnalog = false;
            uint16_t pressedNow = 0u;
            uint16_t releasedNow = 0u;
            double logElapsedSec = 0.0;

            {
                std::lock_guard<std::mutex> lock(g_padStateMutex);
                if (PadPortState *sharedPortState = lookupPadPortStateLocked(port, slot))
                {
                    sharedPortState->lastInput = state;
                    std::memcpy(sharedPortState->lastData, outData, sizeof(sharedPortState->lastData));
                    sharedPortState->lastUsedOverride = useOverride;
                    sharedPortState->lastUsedBackend = usedBackend;
                    sharedPortState->lastReadOk = true;
                    sharedPortState->lastReadDataAddr = dataAddr;
                    ++sharedPortState->readCount;

                    if (inputLogEnabled())
                    {
                        static const auto s_inputLogStart = std::chrono::steady_clock::now();
                        const auto now = std::chrono::steady_clock::now();
                        logElapsedSec = std::chrono::duration<double>(now - s_inputLogStart).count();

                        const uint8_t curL2 = state.hasAnalogPressure ? state.pressure[10] : (((state.buttons & kPadBtnL2) == 0u) ? 0xFFu : 0u);
                        const uint8_t curR2 = state.hasAnalogPressure ? state.pressure[11] : (((state.buttons & kPadBtnR2) == 0u) ? 0xFFu : 0u);

                        if (!sharedPortState->hasLoggedInputInit)
                        {
                            sharedPortState->hasLoggedInputInit = true;
                            sharedPortState->loggedButtons = state.buttons;
                            sharedPortState->loggedLx = state.lx;
                            sharedPortState->loggedLy = state.ly;
                            sharedPortState->loggedRx = state.rx;
                            sharedPortState->loggedRy = state.ry;
                            sharedPortState->loggedL2 = curL2;
                            sharedPortState->loggedR2 = curR2;
                            sharedPortState->lastAnalogLogTime = now;
                            if (state.buttons != 0xFFFFu)
                            {
                                pressedNow = static_cast<uint16_t>(~state.buttons);
                                logEdge = true;
                            }
                        }
                        else
                        {
                            pressedNow = static_cast<uint16_t>(sharedPortState->loggedButtons & ~state.buttons);
                            releasedNow = static_cast<uint16_t>(~sharedPortState->loggedButtons & state.buttons);
                            if (pressedNow != 0u || releasedNow != 0u)
                            {
                                logEdge = true;
                                sharedPortState->loggedButtons = state.buttons;
                                sharedPortState->loggedLx = state.lx;
                                sharedPortState->loggedLy = state.ly;
                                sharedPortState->loggedRx = state.rx;
                                sharedPortState->loggedRy = state.ry;
                                sharedPortState->loggedL2 = curL2;
                                sharedPortState->loggedR2 = curR2;
                                sharedPortState->lastAnalogLogTime = now;
                            }
                            else
                            {
                                auto axisChanged = [](uint8_t cur, uint8_t prev, uint8_t center, int thresh) -> bool
                                {
                                    const int diff = std::abs(static_cast<int>(cur) - static_cast<int>(prev));
                                    if (diff >= thresh)
                                        return true;
                                    return (cur == center && prev != center);
                                };
                                const bool stickChanged =
                                    axisChanged(state.lx, sharedPortState->loggedLx, kPadAnalogCenter, 24) ||
                                    axisChanged(state.ly, sharedPortState->loggedLy, kPadAnalogCenter, 24) ||
                                    axisChanged(state.rx, sharedPortState->loggedRx, kPadAnalogCenter, 24) ||
                                    axisChanged(state.ry, sharedPortState->loggedRy, kPadAnalogCenter, 24);
                                const bool trigChanged =
                                    axisChanged(curL2, sharedPortState->loggedL2, 0u, 32) ||
                                    axisChanged(curR2, sharedPortState->loggedR2, 0u, 32);

                                if ((stickChanged || trigChanged) &&
                                    std::chrono::duration_cast<std::chrono::milliseconds>(now - sharedPortState->lastAnalogLogTime).count() >= 100)
                                {
                                    logAnalog = true;
                                    sharedPortState->loggedLx = state.lx;
                                    sharedPortState->loggedLy = state.ly;
                                    sharedPortState->loggedRx = state.rx;
                                    sharedPortState->loggedRy = state.ry;
                                    sharedPortState->loggedL2 = curL2;
                                    sharedPortState->loggedR2 = curR2;
                                    sharedPortState->lastAnalogLogTime = now;
                                }
                            }
                        }
                    }
                }
            }

            if (logEdge || logAnalog)
            {
                const uint16_t heldMask = static_cast<uint16_t>(~state.buttons);
                const uint8_t curL2 = state.hasAnalogPressure ? state.pressure[10] : (((state.buttons & kPadBtnL2) == 0u) ? 0xFFu : 0u);
                const uint8_t curR2 = state.hasAnalogPressure ? state.pressure[11] : (((state.buttons & kPadBtnR2) == 0u) ? 0xFFu : 0u);
                const std::string heldStr = formatButtonMask(heldMask);

                if (logEdge)
                {
                    std::string delta;
                    if (pressedNow != 0u)
                    {
                        delta += '+';
                        delta += formatButtonMask(pressedNow);
                    }
                    if (releasedNow != 0u)
                    {
                        if (!delta.empty())
                            delta += ' ';
                        delta += '-';
                        delta += formatButtonMask(releasedNow);
                    }
                    std::fprintf(stderr,
                                 "[input] t=%.3fs port=%d %s held=[%s] raw=0x%04x L=(%u,%u) R=(%u,%u) L2=%u R2=%u\n",
                                 logElapsedSec, port, delta.c_str(), heldStr.c_str(), state.buttons,
                                 static_cast<unsigned>(state.lx), static_cast<unsigned>(state.ly),
                                 static_cast<unsigned>(state.rx), static_cast<unsigned>(state.ry),
                                 static_cast<unsigned>(curL2), static_cast<unsigned>(curR2));
                }
                else
                {
                    std::fprintf(stderr,
                                 "[input] t=%.3fs port=%d ANALOG held=[%s] raw=0x%04x L=(%u,%u) R=(%u,%u) L2=%u R2=%u\n",
                                 logElapsedSec, port, heldStr.c_str(), state.buttons,
                                 static_cast<unsigned>(state.lx), static_cast<unsigned>(state.ly),
                                 static_cast<unsigned>(state.rx), static_cast<unsigned>(state.ry),
                                 static_cast<unsigned>(curL2), static_cast<unsigned>(curR2));
                }
                std::fflush(stderr);
            }

            return true;
        }
    }

    void PadSyncCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void scePadEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            resetPadStateLocked();
        }
        ps2_pad_host::stopAllRumble();
        setReturnS32(ctx, 1);
    }

    void scePadEnterPressMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->pressureEnabled = true;
        portState->reqState = 0u;
        queueExecCmdStateLocked(*portState);
        setReturnS32(ctx, 1);
    }

    void scePadExitPressMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->pressureEnabled = false;
        portState->reqState = 0u;
        queueExecCmdStateLocked(*portState);
        setReturnS32(ctx, 1);
    }

    void scePadGetButtonMask(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        const uint16_t mask = portState ? portState->buttonMask : 0xFFFFu;
        setReturnS32(ctx, static_cast<int32_t>(mask));
    }

    void scePadGetDmaStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        const uint32_t dmaAddr = portState ? portState->dmaAddr : getRegU32(ctx, 6);
        setReturnU32(ctx, dmaAddr);
    }

    void scePadGetFrameCount(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        static std::atomic<uint32_t> frameCount{0};
        setReturnU32(ctx, frameCount++);
    }

    void scePadGetModVersion(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        // Arbitrary non-zero module version.
        setReturnS32(ctx, 0x0200);
    }

    void scePadGetPortMax(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 2);
    }

    void scePadGetReqState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        setReturnS32(ctx, static_cast<int32_t>(portState ? portState->reqState : 0u));
    }

    void scePadGetSlotMax(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        // Most games use one slot unless multitap is active.
        setReturnS32(ctx, 1);
    }

    void scePadGetState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        int32_t state = kPadStateDisconnected;
        if (portState && portState->open)
        {
            if (portState->transientState != 0u)
            {
                state = static_cast<int32_t>(portState->transientState);
                portState->transientState = 0u;
            }
            else
            {
                state = kPadStateStable;
            }
        }
        setReturnS32(ctx, state);
    }

    void scePadInfoAct(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const int32_t act = static_cast<int32_t>(getRegU32(ctx, 6));
        const int32_t cmd = static_cast<int32_t>(getRegU32(ctx, 7));
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(port, slot);
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        if (act < 0)
        {
            setReturnS32(ctx, 2); // DualShock 2: small + large motors
            return;
        }
        if (act > 1)
        {
            setReturnS32(ctx, 0);
            return;
        }

        switch (cmd)
        {
        case 1: // PAD_ACTFUNC
        case 2: // PAD_ACTSUB
            setReturnS32(ctx, 1);
            return;
        case 3: // PAD_ACTSIZE (0 = 1-bit motor, 1 = 1-byte motor)
            setReturnS32(ctx, (act == 0) ? 0 : 1);
            return;
        case 4: // PAD_ACTCURR
            setReturnS32(ctx, (act == 0) ? 0x0A : 0x14);
            return;
        default:
            setReturnS32(ctx, 1);
            return;
        }
    }

    void scePadInfoComb(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        // No combined modes reported.
        setReturnS32(ctx, 0);
    }

    void scePadInfoMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;

        const int32_t infoMode = static_cast<int32_t>(getRegU32(ctx, 6)); // a2
        const int32_t index = static_cast<int32_t>(getRegU32(ctx, 7));    // a3
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        const int32_t currentId = portState->analogMode ? kPadTypeDualShock : kPadTypeDigital;
        switch (infoMode)
        {
        case 1: // PAD_MODECURID
            setReturnS32(ctx, currentId);
            return;
        case 2: // PAD_MODECUREXID
            setReturnS32(ctx, currentId);
            return;
        case 3: // PAD_MODECUROFFS
            setReturnS32(ctx, portState->analogMode ? 1 : 0);
            return;
        case 4: // PAD_MODETABLE
            if (index == -1)
            {
                setReturnS32(ctx, 2); // supported modes: Digital (4) and DualShock (7)
            }
            else if (index == 0)
            {
                setReturnS32(ctx, kPadTypeDigital);
            }
            else if (index == 1)
            {
                setReturnS32(ctx, kPadTypeDualShock);
            }
            else
            {
                setReturnS32(ctx, 0);
            }
            return;
        default:
            setReturnS32(ctx, 0);
            return;
        }
    }

    void scePadInfoPressMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        setReturnS32(ctx, (portState && portState->open) ? 1 : 0);
    }

    void scePadInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            resetPadStateLocked();
        }
        setReturnS32(ctx, 1);
    }

    void scePadInit2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        scePadInit(rdram, ctx, runtime);
    }

    void scePadPortClose(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        const int port = static_cast<int>(getRegU32(ctx, 4));
        const int slot = static_cast<int>(getRegU32(ctx, 5));
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(port, slot);
        if (!portState)
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->open = false;
        portState->pressureEnabled = false;
        portState->reqState = 0u;
        portState->transientState = 0u;
        std::memset(portState->actDirect, 0, sizeof(portState->actDirect));
        portState->lastRumbleSmall = 0u;
        portState->lastRumbleLarge = 0u;
        ps2_pad_host::setRumble(port, 0u, 0u);
        setReturnS32(ctx, 1);
    }

    void scePadPortOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t dmaAddr = getRegU32(ctx, 6);
        uint8_t *dmaStr = getMemPtr(rdram, dmaAddr);
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || (dmaAddr != 0u && !dmaStr))
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->open = true;
        portState->analogMode = false;     // real pads open DIGITAL
        portState->pressureEnabled = false;
        portState->buttonMask = 0xFFFFu;
        portState->dmaAddr = dmaAddr;
        portState->reqState = 0u;
        portState->transientState = 0u;
        if (dmaStr)
        {
            ps2TraceGuestRangeWrite(rdram, dmaAddr, 32u, "scePadPortOpen", ctx);
            std::memset(dmaStr, 0, 32);
        }
        setReturnS32(ctx, 1);
    }

    void scePadRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int port = static_cast<int>(getRegU32(ctx, 4));
        const int slot = static_cast<int>(getRegU32(ctx, 5));
        const uint32_t dataAddr = getRegU32(ctx, 6);
        uint8_t *data = getMemPtr(rdram, dataAddr);
        if (!data)
        {
            setReturnS32(ctx, 0);
            return;
        }

        ps2TraceGuestRangeWrite(rdram, dataAddr, 32u, "scePadRead", ctx);
        if (!readPadPortData(port, slot, runtime, data, dataAddr))
        {
            setReturnS32(ctx, 0);
            return;
        }

        if (padLogEnabled())
        {
            static std::atomic<int> rawLogCount{0};
            const int n = rawLogCount.fetch_add(1, std::memory_order_relaxed);
            if (n < 3)
            {
                std::fprintf(stderr,
                             "[pad:raw#%d] port=%d slot=%d id=0x%02x btn=(0x%02x,0x%02x) sticks=(%u,%u,%u,%u) "
                             "press=(%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u)\n",
                             n + 1, port, slot, data[1], data[2], data[3],
                             data[4], data[5], data[6], data[7],
                             data[8], data[9], data[10], data[11], data[12], data[13],
                             data[14], data[15], data[16], data[17], data[18], data[19]);
            }
            if (port >= 0 && port < 2)
            {
                static uint8_t lastLoggedId[2] = {0u, 0u};
                if (data[1] != lastLoggedId[port])
                {
                    lastLoggedId[port] = data[1];
                    std::fprintf(stderr,
                                 "[pad:mode] port=%d id=0x%02x btn=(0x%02x,0x%02x) "
                                 "press=(%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u)\n",
                                 port, data[1], data[2], data[3],
                                 data[8], data[9], data[10], data[11], data[12], data[13],
                                 data[14], data[15], data[16], data[17], data[18], data[19]);
                }
            }
        }

        PS2_IF_AGRESSIVE_LOGS({
            if (g_padReadLogCount < 48)
            {
                const int gamepad = findFirstGamepad();
                const bool gamepadStartPressed =
                    (gamepad >= 0) && IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_MIDDLE_RIGHT);
                const bool startPressed = (data[2] != 0xFFu || data[3] != 0xFFu ||
                                           IsKeyDown(KEY_ENTER) || gamepadStartPressed);
                if (startPressed)
                {
                    const uint32_t guestButtons =
                        (static_cast<uint32_t>(static_cast<uint8_t>(data[2] ^ 0xFFu)) << 8) |
                        static_cast<uint32_t>(static_cast<uint8_t>(data[3] ^ 0xFFu));
                    std::printf("[padread] port=%d slot=%d data2=0x%02x data3=0x%02x guestButtons=0x%04x enter=%d gamepadStart=%d\n",
                                port, slot, data[2], data[3], guestButtons,
                                IsKeyDown(KEY_ENTER) ? 1 : 0, gamepadStartPressed ? 1 : 0);
                    ++g_padReadLogCount;
                }
            }
        });

        setReturnS32(ctx, 1);
    }

    void scePadReqIntToStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t state = getRegU32(ctx, 4);
        const uint32_t strAddr = getRegU32(ctx, 5);
        char *buf = reinterpret_cast<char *>(getMemPtr(rdram, strAddr));
        if (!buf)
        {
            setReturnS32(ctx, -1);
            return;
        }

        const char *text = (state == 0) ? "COMPLETE" : "BUSY";
        std::strncpy(buf, text, 31);
        buf[31] = '\0';
        setReturnS32(ctx, 0);
    }

    void scePadSetActAlign(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const int port = static_cast<int>(getRegU32(ctx, 4));
        const int slot = static_cast<int>(getRegU32(ctx, 5));
        const uint32_t alignAddr = getRegU32(ctx, 6);
        const uint8_t *alignPtr = getConstMemPtr(rdram, alignAddr);
        if (!alignPtr)
        {
            setReturnS32(ctx, 0);
            return;
        }

        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(port, slot);
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        std::memcpy(portState->actAlign, alignPtr, sizeof(portState->actAlign));
        std::memset(portState->actDirect, 0, sizeof(portState->actDirect));
        portState->lastRumbleSmall = 0u;
        portState->lastRumbleLarge = 0u;
        ps2_pad_host::setRumble(port, 0u, 0u);
        portState->reqState = 0u;
        queueExecCmdStateLocked(*portState);

        if (padLogEnabled())
        {
            std::fprintf(stderr, "[pad:act] SetActAlign port=%d slot=%d align=[%02x %02x %02x %02x %02x %02x]\n",
                         port, slot,
                         portState->actAlign[0], portState->actAlign[1], portState->actAlign[2],
                         portState->actAlign[3], portState->actAlign[4], portState->actAlign[5]);
        }
        setReturnS32(ctx, 1);
    }

    void scePadSetActDirect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const int port = static_cast<int>(getRegU32(ctx, 4));
        const int slot = static_cast<int>(getRegU32(ctx, 5));
        const uint32_t directAddr = getRegU32(ctx, 6);
        const uint8_t *directPtr = getConstMemPtr(rdram, directAddr);
        if (!directPtr)
        {
            setReturnS32(ctx, 0);
            return;
        }

        uint8_t smallMotor = 0u;
        uint8_t largeMotor = 0u;
        bool logChange = false;
        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            PadPortState *portState = lookupPadPortStateLocked(port, slot);
            if (!portState || !portState->open)
            {
                setReturnS32(ctx, 0);
                return;
            }

            std::memcpy(portState->actDirect, directPtr, sizeof(portState->actDirect));
            for (size_t i = 0; i < sizeof(portState->actAlign); ++i)
            {
                if (portState->actAlign[i] == 0u)
                    smallMotor = portState->actDirect[i];
                else if (portState->actAlign[i] == 1u)
                    largeMotor = portState->actDirect[i];
            }

            if (padLogEnabled() &&
                (smallMotor != portState->lastRumbleSmall || largeMotor != portState->lastRumbleLarge))
            {
                logChange = true;
            }
            portState->lastRumbleSmall = smallMotor;
            portState->lastRumbleLarge = largeMotor;
        }

        ps2_pad_host::setRumble(port, smallMotor, largeMotor);
        if (logChange)
        {
            std::fprintf(stderr, "[pad:act] SetActDirect port=%d small=%u large=%u\n",
                         port, static_cast<unsigned>(smallMotor), static_cast<unsigned>(largeMotor));
        }
        setReturnS32(ctx, 1);
    }

    void scePadSetButtonInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (portState && portState->open)
        {
            portState->buttonMask = static_cast<uint16_t>(getRegU32(ctx, 6));
            portState->reqState = 0u;
            queueExecCmdStateLocked(*portState);
        }
        setReturnS32(ctx, 1);
    }

    void scePadSetMainMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->analogMode = (getRegU32(ctx, 6) != 0u);
        portState->reqState = 0u;
        queueExecCmdStateLocked(*portState);
        setReturnS32(ctx, 1);
    }

    void scePadSetReqState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (portState && portState->open)
        {
            portState->reqState = static_cast<uint32_t>(getRegU32(ctx, 6) ? 1u : 0u);
            queueExecCmdStateLocked(*portState);
        }
        setReturnS32(ctx, 1);
    }

    void scePadSetVrefParam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 1);
    }

    void scePadSetWarningLevel(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 0);
    }

    void scePadStateIntToStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t state = getRegU32(ctx, 4);
        const uint32_t strAddr = getRegU32(ctx, 5);
        char *buf = reinterpret_cast<char *>(getMemPtr(rdram, strAddr));
        if (!buf)
        {
            setReturnS32(ctx, -1);
            return;
        }

        const char *text = "UNKNOWN";
        if (state == 6)
        {
            text = "STABLE";
        }
        else if (state == 1)
        {
            text = "FINDPAD";
        }
        else if (state == 5)
        {
            text = "EXECCMD";
        }
        else if (state == 0)
        {
            text = "DISCONNECTED";
        }

        std::strncpy(buf, text, 31);
        buf[31] = '\0';
        setReturnS32(ctx, 0);
    }

    PadDebugSnapshot getPadDebugSnapshot()
    {
        PadDebugSnapshot snapshot{};
        {
            std::lock_guard<std::mutex> lock(g_padOverrideMutex);
            snapshot.overrideEnabled = g_padOverrideEnabled;
            snapshot.overrideButtons = g_padOverrideState.buttons;
            snapshot.overrideRx = g_padOverrideState.rx;
            snapshot.overrideRy = g_padOverrideState.ry;
            snapshot.overrideLx = g_padOverrideState.lx;
            snapshot.overrideLy = g_padOverrideState.ly;
        }

        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            snapshot.readLogCount = g_padReadLogCount;
            for (size_t port = 0; port < kPadDebugPortCount; ++port)
            {
                for (size_t slot = 0; slot < kPadDebugSlotCount; ++slot)
                {
                    const PadPortState &src = g_padPorts[port];
                    PadDebugPortSnapshot &dst = snapshot.ports[port][slot];
                    dst.open = src.open;
                    dst.analogMode = src.analogMode;
                    dst.pressureEnabled = src.pressureEnabled;
                    dst.lastUsedOverride = src.lastUsedOverride;
                    dst.lastUsedBackend = src.lastUsedBackend;
                    dst.lastReadOk = src.lastReadOk;
                    dst.buttonMask = src.buttonMask;
                    dst.lastButtons = src.lastInput.buttons;
                    dst.dmaAddr = src.dmaAddr;
                    dst.reqState = src.reqState;
                    dst.readCount = src.readCount;
                    dst.lastReadDataAddr = src.lastReadDataAddr;
                    dst.rx = src.lastInput.rx;
                    dst.ry = src.lastInput.ry;
                    dst.lx = src.lastInput.lx;
                    dst.ly = src.lastInput.ly;
                    std::memcpy(dst.lastData, src.lastData, sizeof(dst.lastData));
                }
            }
        }
        return snapshot;
    }

    namespace
    {
        // MSAE_PAD_REPLAY=<path> -- deterministic input replay. Consumes the `[input]`
        // lines that MSAE_INPUT_LOG writes (extracted by the play_*.bat wrappers) and
        // feeds them back through the pad override path, so an identical race window is
        // reproducible on every run. That makes FPS A/B meaningful and lets a GS digest
        // difference be attributed to code changes instead of pack/spread variation.
        struct PadReplayRecord
        {
            double t = 0.0;
            int port = 0;
            uint16_t buttons = 0;
            uint8_t lx = 128;
            uint8_t ly = 128;
            uint8_t rx = 128;
            uint8_t ry = 128;
        };

        struct PadReplay
        {
            bool enabled = false;
            bool loaded = false;
            bool active = false;
            std::vector<PadReplayRecord> records;
            size_t cursor[2] = {0u, 0u};
            std::chrono::steady_clock::time_point start{};
        };

        PadReplay &padReplayState()
        {
            static PadReplay r;
            static bool init = false;
            if (!init)
            {
                init = true;
                const char *path = std::getenv("MSAE_PAD_REPLAY");
                r.enabled = path != nullptr && path[0] != '\0';
                if (!r.enabled)
                {
                    return r;
                }
                std::ifstream file(path);
                std::string line;
                while (std::getline(file, line))
                {
                    if (line.find("[input]") == std::string::npos)
                    {
                        continue;
                    }
                    const char *t = std::strstr(line.c_str(), "t=");
                    const char *pt = std::strstr(line.c_str(), "port=");
                    const char *raw = std::strstr(line.c_str(), "raw=0x");
                    const char *l = std::strstr(line.c_str(), "L=(");
                    const char *rr = std::strstr(line.c_str(), "R=(");
                    if (t == nullptr || pt == nullptr || raw == nullptr || l == nullptr || rr == nullptr)
                    {
                        continue;
                    }
                    PadReplayRecord rec;
                    rec.t = std::strtod(t + 2, nullptr);
                    rec.port = static_cast<int>(std::strtol(pt + 5, nullptr, 10));
                    rec.buttons = static_cast<uint16_t>(std::strtoul(raw + 6, nullptr, 16));
                    rec.lx = static_cast<uint8_t>(std::strtoul(l + 3, nullptr, 10));
                    const char *comma = std::strchr(l + 3, ',');
                    rec.ly = static_cast<uint8_t>(std::strtoul(comma ? comma + 1 : l + 3, nullptr, 10));
                    rec.rx = static_cast<uint8_t>(std::strtoul(rr + 3, nullptr, 10));
                    const char *comma2 = std::strchr(rr + 3, ',');
                    rec.ry = static_cast<uint8_t>(std::strtoul(comma2 ? comma2 + 1 : rr + 3, nullptr, 10));
                    r.records.push_back(rec);
                }
                r.loaded = !r.records.empty();
                std::fprintf(stderr, "[pad:replay] %s: %zu records (%s)\n", path, r.records.size(),
                             r.loaded ? "armed" : "EMPTY - falling back to live input");
                std::fflush(stderr);
            }
            return r;
        }
    }

    void padReplayTick(int port)
    {
        PadReplay &r = padReplayState();
        if (!r.enabled || !r.loaded || port < 0 || port > 1)
        {
            return;
        }
        if (!r.active)
        {
            r.active = true;
            r.start = std::chrono::steady_clock::now();
            return;
        }
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - r.start).count();
        const PadReplayRecord *latest = nullptr;
        while (r.cursor[port] < r.records.size() && r.records[r.cursor[port]].t <= elapsed)
        {
            if (r.records[r.cursor[port]].port == port)
            {
                latest = &r.records[r.cursor[port]];
            }
            ++r.cursor[port];
        }
        if (latest == nullptr)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(g_padOverrideMutex);
        g_padOverrideEnabled = true;
        g_padOverrideState.buttons = latest->buttons;
        g_padOverrideState.lx = latest->lx;
        g_padOverrideState.ly = latest->ly;
        g_padOverrideState.rx = latest->rx;
        g_padOverrideState.ry = latest->ry;
    }

    void setPadOverrideState(uint16_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry)
    {
        std::lock_guard<std::mutex> lock(g_padOverrideMutex);
        g_padOverrideEnabled = true;
        g_padOverrideState.buttons = buttons;
        g_padOverrideState.lx = lx;
        g_padOverrideState.ly = ly;
        g_padOverrideState.rx = rx;
        g_padOverrideState.ry = ry;
    }

    void clearPadOverrideState()
    {
        std::lock_guard<std::mutex> lock(g_padOverrideMutex);
        g_padOverrideEnabled = false;
        g_padOverrideState = PadInputState{};
    }
}
