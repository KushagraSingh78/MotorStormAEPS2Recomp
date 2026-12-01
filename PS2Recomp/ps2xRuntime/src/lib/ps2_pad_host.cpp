#include "ps2_pad_host.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ps2_pad_host
{
    namespace
    {
        constexpr int kMaxPorts = 2;

        // PS2 DualShock 2 active-low button bit masks
        constexpr uint16_t kBtnSelect = 1u << 0;
        constexpr uint16_t kBtnL3 = 1u << 1;
        constexpr uint16_t kBtnR3 = 1u << 2;
        constexpr uint16_t kBtnStart = 1u << 3;
        constexpr uint16_t kBtnUp = 1u << 4;
        constexpr uint16_t kBtnRight = 1u << 5;
        constexpr uint16_t kBtnDown = 1u << 6;
        constexpr uint16_t kBtnLeft = 1u << 7;
        constexpr uint16_t kBtnL2 = 1u << 8;
        constexpr uint16_t kBtnR2 = 1u << 9;
        constexpr uint16_t kBtnL1 = 1u << 10;
        constexpr uint16_t kBtnR1 = 1u << 11;
        constexpr uint16_t kBtnTriangle = 1u << 12;
        constexpr uint16_t kBtnCircle = 1u << 13;
        constexpr uint16_t kBtnCross = 1u << 14;
        constexpr uint16_t kBtnSquare = 1u << 15;

        constexpr uint8_t kTriggerDigitalThreshold = 48u; // ~19% pull engages digital L2/R2

        bool getEnvFlagDefaultTrue(const char *name)
        {
            const char *v = std::getenv(name);
            if (!v || !*v)
                return true;
            return std::atoi(v) != 0;
        }

        float readStickDeadzone()
        {
            const char *v = std::getenv("MSAE_STICK_DEADZONE");
            if (!v || !*v)
                return 0.12f;
            const float parsed = std::strtof(v, nullptr);
            return std::clamp(parsed, 0.0f, 0.5f);
        }

        float readRumbleGain()
        {
            if (!getEnvFlagDefaultTrue("MSAE_RUMBLE"))
                return 0.0f;
            const char *v = std::getenv("MSAE_RUMBLE_GAIN");
            if (!v || !*v)
                return 1.0f;
            const float parsed = std::strtof(v, nullptr);
            return std::clamp(parsed, 0.0f, 1.0f);
        }

        void applyRadialDeadzone(float rawX, float rawY, float deadzone, uint8_t &outX, uint8_t &outY)
        {
            const float mag = std::sqrt(rawX * rawX + rawY * rawY);
            if (mag <= deadzone || mag < 1e-6f)
            {
                outX = 0x80u;
                outY = 0x80u;
                return;
            }
            const float scaledMag = std::clamp((mag - deadzone) / (1.0f - deadzone), 0.0f, 1.0f);
            const float invMag = 1.0f / mag;
            const float nx = std::clamp(rawX * invMag * scaledMag, -1.0f, 1.0f);
            const float ny = std::clamp(rawY * invMag * scaledMag, -1.0f, 1.0f);
            outX = static_cast<uint8_t>(std::clamp<long>(std::lround((nx + 1.0f) * 127.5f), 0L, 255L));
            outY = static_cast<uint8_t>(std::clamp<long>(std::lround((ny + 1.0f) * 127.5f), 0L, 255L));
        }

        void computeHostRumbleLevels(uint8_t smallMotor, uint8_t largeMotor, float gain,
                                     uint16_t &outLowFreq, uint16_t &outHighFreq)
        {
            if (gain <= 0.0f)
            {
                outLowFreq = 0u;
                outHighFreq = 0u;
                return;
            }
            const float lowNorm = (static_cast<float>(largeMotor) / 255.0f) * gain;
            // PS2 small motor is 1-bit binary (0 or 1, though some titles write 0..255).
            const float highNorm = (smallMotor == 0u)
                                       ? 0.0f
                                       : ((smallMotor == 1u) ? gain : (static_cast<float>(smallMotor) / 255.0f) * gain);
            outLowFreq = static_cast<uint16_t>(std::clamp<long>(std::lround(lowNorm * 65535.0f), 0L, 65535L));
            outHighFreq = static_cast<uint16_t>(std::clamp<long>(std::lround(highNorm * 65535.0f), 0L, 65535L));
        }

#if defined(_WIN32)
        // Standard SDL2 GameController C ABI definitions
        constexpr uint32_t kSdlInitJoystick = 0x00000200u;
        constexpr uint32_t kSdlInitGameController = 0x00002000u;

        constexpr int kSdlBtnA = 0;
        constexpr int kSdlBtnB = 1;
        constexpr int kSdlBtnX = 2;
        constexpr int kSdlBtnY = 3;
        constexpr int kSdlBtnBack = 4;
        constexpr int kSdlBtnStart = 6;
        constexpr int kSdlBtnLeftStick = 7;
        constexpr int kSdlBtnRightStick = 8;
        constexpr int kSdlBtnLeftShoulder = 9;
        constexpr int kSdlBtnRightShoulder = 10;
        constexpr int kSdlBtnDpadUp = 11;
        constexpr int kSdlBtnDpadDown = 12;
        constexpr int kSdlBtnDpadLeft = 13;
        constexpr int kSdlBtnDpadRight = 14;

        constexpr int kSdlAxisLeftX = 0;
        constexpr int kSdlAxisLeftY = 1;
        constexpr int kSdlAxisRightX = 2;
        constexpr int kSdlAxisRightY = 3;
        constexpr int kSdlAxisTriggerLeft = 4;
        constexpr int kSdlAxisTriggerRight = 5;

        struct SdlApi
        {
            HMODULE dll = nullptr;
            bool initialized = false;

            int (*SetHint)(const char *name, const char *value) = nullptr;
            int (*InitSubSystem)(uint32_t flags) = nullptr;
            void (*QuitSubSystem)(uint32_t flags) = nullptr;
            void (*GameControllerUpdate)() = nullptr;
            int (*NumJoysticks)() = nullptr;
            int (*IsGameController)(int joystickIndex) = nullptr;
            int32_t (*JoystickGetDeviceInstanceID)(int deviceIndex) = nullptr;
            void *(*GameControllerOpen)(int joystickIndex) = nullptr;
            void (*GameControllerClose)(void *gamecontroller) = nullptr;
            int (*GameControllerGetAttached)(void *gamecontroller) = nullptr;
            const char *(*GameControllerName)(void *gamecontroller) = nullptr;
            uint8_t (*GameControllerGetButton)(void *gamecontroller, int button) = nullptr;
            int16_t (*GameControllerGetAxis)(void *gamecontroller, int axis) = nullptr;
            int (*GameControllerRumble)(void *gamecontroller, uint16_t lowFreq, uint16_t highFreq, uint32_t durationMs) = nullptr;
            int (*GameControllerHasRumble)(void *gamecontroller) = nullptr;
            void *(*RWFromFile)(const char *file, const char *mode) = nullptr;
            int (*GameControllerAddMappingsFromRW)(void *rw, int freerw) = nullptr;
            const char *(*GetError)() = nullptr;
        };

        // XInput C ABI definitions (loaded dynamically when SDL2 is unavailable)
        struct XInputGamepad
        {
            WORD wButtons;
            BYTE bLeftTrigger;
            BYTE bRightTrigger;
            SHORT sThumbLX;
            SHORT sThumbLY;
            SHORT sThumbRX;
            SHORT sThumbRY;
        };

        struct XInputState
        {
            DWORD dwPacketNumber;
            XInputGamepad Gamepad;
        };

        struct XInputVibration
        {
            WORD wLeftMotorSpeed;
            WORD wRightMotorSpeed;
        };

        constexpr WORD kXiDpadUp = 0x0001u;
        constexpr WORD kXiDpadDown = 0x0002u;
        constexpr WORD kXiDpadLeft = 0x0004u;
        constexpr WORD kXiDpadRight = 0x0008u;
        constexpr WORD kXiStart = 0x0010u;
        constexpr WORD kXiBack = 0x0020u;
        constexpr WORD kXiLeftThumb = 0x0040u;
        constexpr WORD kXiRightThumb = 0x0080u;
        constexpr WORD kXiLeftShoulder = 0x0100u;
        constexpr WORD kXiRightShoulder = 0x0200u;
        constexpr WORD kXiA = 0x1000u;
        constexpr WORD kXiB = 0x2000u;
        constexpr WORD kXiX = 0x4000u;
        constexpr WORD kXiY = 0x8000u;

        struct XInputApi
        {
            HMODULE dll = nullptr;
            DWORD(WINAPI *GetState)(DWORD dwUserIndex, XInputState *pState) = nullptr;
            DWORD(WINAPI *SetState)(DWORD dwUserIndex, XInputVibration *pVibration) = nullptr;
        };
#endif

        struct RumbleTarget
        {
            uint8_t smallMotor = 0u;
            uint8_t largeMotor = 0u;
            uint16_t lastLow = 0u;
            uint16_t lastHigh = 0u;
            std::chrono::steady_clock::time_point lastSendTime{};
        };

        struct ControllerManagerState
        {
            std::mutex mutex;
            bool inited = false;
            float deadzone = 0.12f;
            float rumbleGain = 1.0f;
            std::array<HostPadState, kMaxPorts> states{};
            std::array<RumbleTarget, kMaxPorts> rumble{};

#if defined(_WIN32)
            SdlApi sdl{};
            std::array<void *, kMaxPorts> sdlControllers{};
            std::array<int32_t, kMaxPorts> sdlInstanceIds{{-1, -1}};
            XInputApi xinput{};
            std::array<bool, kMaxPorts> xinputConnected{};
#endif
        };

        ControllerManagerState &mgr()
        {
            static ControllerManagerState instance;
            return instance;
        }

#if defined(_WIN32)
        template <typename Fn>
        bool loadProc(HMODULE dll, const char *name, Fn &outFn)
        {
            outFn = reinterpret_cast<Fn>(GetProcAddress(dll, name));
            return outFn != nullptr;
        }

        bool tryInitSdl(ControllerManagerState &s)
        {
            s.sdl.dll = LoadLibraryA("SDL2.dll");
            if (!s.sdl.dll)
                return false;

            const bool ok =
                loadProc(s.sdl.dll, "SDL_SetHint", s.sdl.SetHint) &&
                loadProc(s.sdl.dll, "SDL_InitSubSystem", s.sdl.InitSubSystem) &&
                loadProc(s.sdl.dll, "SDL_QuitSubSystem", s.sdl.QuitSubSystem) &&
                loadProc(s.sdl.dll, "SDL_GameControllerUpdate", s.sdl.GameControllerUpdate) &&
                loadProc(s.sdl.dll, "SDL_NumJoysticks", s.sdl.NumJoysticks) &&
                loadProc(s.sdl.dll, "SDL_IsGameController", s.sdl.IsGameController) &&
                loadProc(s.sdl.dll, "SDL_JoystickGetDeviceInstanceID", s.sdl.JoystickGetDeviceInstanceID) &&
                loadProc(s.sdl.dll, "SDL_GameControllerOpen", s.sdl.GameControllerOpen) &&
                loadProc(s.sdl.dll, "SDL_GameControllerClose", s.sdl.GameControllerClose) &&
                loadProc(s.sdl.dll, "SDL_GameControllerGetAttached", s.sdl.GameControllerGetAttached) &&
                loadProc(s.sdl.dll, "SDL_GameControllerName", s.sdl.GameControllerName) &&
                loadProc(s.sdl.dll, "SDL_GameControllerGetButton", s.sdl.GameControllerGetButton) &&
                loadProc(s.sdl.dll, "SDL_GameControllerGetAxis", s.sdl.GameControllerGetAxis) &&
                loadProc(s.sdl.dll, "SDL_GameControllerRumble", s.sdl.GameControllerRumble);

            loadProc(s.sdl.dll, "SDL_GameControllerHasRumble", s.sdl.GameControllerHasRumble);
            loadProc(s.sdl.dll, "SDL_RWFromFile", s.sdl.RWFromFile);
            loadProc(s.sdl.dll, "SDL_GameControllerAddMappingsFromRW", s.sdl.GameControllerAddMappingsFromRW);
            loadProc(s.sdl.dll, "SDL_GetError", s.sdl.GetError);

            if (!ok)
            {
                FreeLibrary(s.sdl.dll);
                s.sdl = SdlApi{};
                return false;
            }

            // Enable HIDAPI & background input for Switch Pro/Joy-Con, DualShock 4, DualSense, Xbox, etc.
            s.sdl.SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
            s.sdl.SetHint("SDL_JOYSTICK_HIDAPI", "1");
            s.sdl.SetHint("SDL_JOYSTICK_HIDAPI_PS4", "1");
            s.sdl.SetHint("SDL_JOYSTICK_HIDAPI_PS4_RUMBLE", "1");
            s.sdl.SetHint("SDL_JOYSTICK_HIDAPI_PS5", "1");
            s.sdl.SetHint("SDL_JOYSTICK_HIDAPI_PS5_RUMBLE", "1");
            s.sdl.SetHint("SDL_JOYSTICK_HIDAPI_SWITCH", "1");
            s.sdl.SetHint("SDL_JOYSTICK_HIDAPI_JOY_CONS", "1");
            s.sdl.SetHint("SDL_JOYSTICK_HIDAPI_STADIA", "1");
            s.sdl.SetHint("SDL_JOYSTICK_HIDAPI_LUNA", "1");
            s.sdl.SetHint("SDL_JOYSTICK_RAWINPUT", "1");
            // Map by physical button position so A/B/X/Y match DualShock 2 face layout across brands.
            s.sdl.SetHint("SDL_GAMECONTROLLER_USE_BUTTON_LABELS", "0");

            if (s.sdl.InitSubSystem(kSdlInitJoystick | kSdlInitGameController) != 0)
            {
                std::fprintf(stderr, "[pad] SDL_InitSubSystem(GAMECONTROLLER) failed: %s\n",
                             s.sdl.GetError ? s.sdl.GetError() : "unknown");
                FreeLibrary(s.sdl.dll);
                s.sdl = SdlApi{};
                return false;
            }

            if (s.sdl.RWFromFile && s.sdl.GameControllerAddMappingsFromRW)
            {
                const char *dbPath = std::getenv("MSAE_CONTROLLER_DB");
                const char *candidate = (dbPath && *dbPath) ? dbPath : "gamecontrollerdb.txt";
                if (void *rw = s.sdl.RWFromFile(candidate, "rb"))
                {
                    const int added = s.sdl.GameControllerAddMappingsFromRW(rw, 1);
                    if (added > 0)
                        std::fprintf(stderr, "[pad] Loaded %d custom mappings from %s\n", added, candidate);
                }
            }

            s.sdl.initialized = true;
            std::fprintf(stderr, "[pad] SDL2 GameController subsystem active (rumble=%s gain=%.2f deadzone=%.2f)\n",
                         (s.rumbleGain > 0.0f) ? "on" : "off", s.rumbleGain, s.deadzone);
            return true;
        }

        bool tryInitXInput(ControllerManagerState &s)
        {
            const char *dlls[] = {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"};
            for (const char *name : dlls)
            {
                HMODULE mod = LoadLibraryA(name);
                if (!mod)
                    continue;
                if (loadProc(mod, "XInputGetState", s.xinput.GetState) &&
                    loadProc(mod, "XInputSetState", s.xinput.SetState))
                {
                    s.xinput.dll = mod;
                    std::fprintf(stderr, "[pad] XInput fallback active (%s)\n", name);
                    return true;
                }
                FreeLibrary(mod);
            }
            return false;
        }

        void pollSdlLocked(ControllerManagerState &s, const std::chrono::steady_clock::time_point now)
        {
            s.sdl.GameControllerUpdate();

            // 1. Detach disconnected controllers
            for (int port = 0; port < kMaxPorts; ++port)
            {
                if (s.sdlControllers[port] && !s.sdl.GameControllerGetAttached(s.sdlControllers[port]))
                {
                    std::fprintf(stderr, "[pad] Port %d disconnected\n", port + 1);
                    s.sdl.GameControllerClose(s.sdlControllers[port]);
                    s.sdlControllers[port] = nullptr;
                    s.sdlInstanceIds[port] = -1;
                    s.states[port] = HostPadState{};
                    s.rumble[port].lastLow = 0u;
                    s.rumble[port].lastHigh = 0u;
                }
            }

            // 2. Attach newly plugged controllers into open ports
            const int numJoy = s.sdl.NumJoysticks();
            for (int i = 0; i < numJoy; ++i)
            {
                if (!s.sdl.IsGameController(i))
                    continue;
                const int32_t instId = s.sdl.JoystickGetDeviceInstanceID(i);
                bool alreadyOwned = false;
                for (int port = 0; port < kMaxPorts; ++port)
                {
                    if (s.sdlControllers[port] && s.sdlInstanceIds[port] == instId)
                    {
                        alreadyOwned = true;
                        break;
                    }
                }
                if (alreadyOwned)
                    continue;

                int freePort = -1;
                for (int port = 0; port < kMaxPorts; ++port)
                {
                    if (!s.sdlControllers[port])
                    {
                        freePort = port;
                        break;
                    }
                }
                if (freePort < 0)
                    break;

                if (void *ctrl = s.sdl.GameControllerOpen(i))
                {
                    s.sdlControllers[freePort] = ctrl;
                    s.sdlInstanceIds[freePort] = instId;
                    s.rumble[freePort].lastLow = 0u;
                    s.rumble[freePort].lastHigh = 0u;
                    const char *name = s.sdl.GameControllerName(ctrl);
                    const int hasRumble = s.sdl.GameControllerHasRumble ? s.sdl.GameControllerHasRumble(ctrl) : 1;
                    std::fprintf(stderr, "[pad] Port %d connected (SDL2): %s (rumble=%d)\n",
                                 freePort + 1, name ? name : "Unknown Controller", hasRumble);
                }
            }

            // 3. Sample state & update rumble per port
            for (int port = 0; port < kMaxPorts; ++port)
            {
                void *ctrl = s.sdlControllers[port];
                if (!ctrl)
                {
                    s.states[port] = HostPadState{};
                    continue;
                }

                HostPadState next{};
                next.connected = true;
                uint16_t btns = 0xFFFFu;
                auto press = [&](int sdlBtn, uint16_t ps2Mask)
                {
                    if (s.sdl.GameControllerGetButton(ctrl, sdlBtn) != 0)
                        btns = static_cast<uint16_t>(btns & ~ps2Mask);
                };

                press(kSdlBtnDpadUp, kBtnUp);
                press(kSdlBtnDpadDown, kBtnDown);
                press(kSdlBtnDpadLeft, kBtnLeft);
                press(kSdlBtnDpadRight, kBtnRight);
                press(kSdlBtnA, kBtnCross);
                press(kSdlBtnB, kBtnCircle);
                press(kSdlBtnX, kBtnSquare);
                press(kSdlBtnY, kBtnTriangle);
                press(kSdlBtnLeftShoulder, kBtnL1);
                press(kSdlBtnRightShoulder, kBtnR1);
                press(kSdlBtnLeftStick, kBtnL3);
                press(kSdlBtnRightStick, kBtnR3);
                press(kSdlBtnBack, kBtnSelect);
                press(kSdlBtnStart, kBtnStart);

                const auto trigToByte = [&](int sdlAxis) -> uint8_t
                {
                    const int raw = s.sdl.GameControllerGetAxis(ctrl, sdlAxis);
                    if (raw <= 0)
                        return 0u;
                    const float norm = std::clamp(static_cast<float>(raw) / 32767.0f, 0.0f, 1.0f);
                    return static_cast<uint8_t>(std::clamp<long>(std::lround(norm * 255.0f), 0L, 255L));
                };
                next.l2Pressure = trigToByte(kSdlAxisTriggerLeft);
                next.r2Pressure = trigToByte(kSdlAxisTriggerRight);
                if (next.l2Pressure >= kTriggerDigitalThreshold)
                    btns = static_cast<uint16_t>(btns & ~kBtnL2);
                if (next.r2Pressure >= kTriggerDigitalThreshold)
                    btns = static_cast<uint16_t>(btns & ~kBtnR2);

                const float lx = std::clamp(static_cast<float>(s.sdl.GameControllerGetAxis(ctrl, kSdlAxisLeftX)) / 32767.0f, -1.0f, 1.0f);
                const float ly = std::clamp(static_cast<float>(s.sdl.GameControllerGetAxis(ctrl, kSdlAxisLeftY)) / 32767.0f, -1.0f, 1.0f);
                const float rx = std::clamp(static_cast<float>(s.sdl.GameControllerGetAxis(ctrl, kSdlAxisRightX)) / 32767.0f, -1.0f, 1.0f);
                const float ry = std::clamp(static_cast<float>(s.sdl.GameControllerGetAxis(ctrl, kSdlAxisRightY)) / 32767.0f, -1.0f, 1.0f);
                applyRadialDeadzone(lx, ly, s.deadzone, next.lx, next.ly);
                applyRadialDeadzone(rx, ry, s.deadzone, next.rx, next.ry);
                next.buttons = btns;
                s.states[port] = next;

                // Apply or refresh rumble
                RumbleTarget &rt = s.rumble[port];
                uint16_t wantLow = 0u;
                uint16_t wantHigh = 0u;
                computeHostRumbleLevels(rt.smallMotor, rt.largeMotor, s.rumbleGain, wantLow, wantHigh);
                const bool changed = (wantLow != rt.lastLow || wantHigh != rt.lastHigh);
                const bool refresh = (wantLow != 0u || wantHigh != 0u) &&
                                     (std::chrono::duration_cast<std::chrono::milliseconds>(now - rt.lastSendTime).count() >= 3000);
                if (changed || refresh)
                {
                    s.sdl.GameControllerRumble(ctrl, wantLow, wantHigh, (wantLow || wantHigh) ? 10000u : 0u);
                    rt.lastLow = wantLow;
                    rt.lastHigh = wantHigh;
                    rt.lastSendTime = now;
                }
            }
        }

        void pollXInputLocked(ControllerManagerState &s, const std::chrono::steady_clock::time_point now)
        {
            for (int port = 0; port < kMaxPorts; ++port)
            {
                XInputState xi{};
                if (s.xinput.GetState(static_cast<DWORD>(port), &xi) != ERROR_SUCCESS)
                {
                    if (s.xinputConnected[port])
                    {
                        std::fprintf(stderr, "[pad] Port %d disconnected (XInput)\n", port + 1);
                        s.xinputConnected[port] = false;
                        s.rumble[port].lastLow = 0u;
                        s.rumble[port].lastHigh = 0u;
                    }
                    s.states[port] = HostPadState{};
                    continue;
                }

                if (!s.xinputConnected[port])
                {
                    s.xinputConnected[port] = true;
                    std::fprintf(stderr, "[pad] Port %d connected (XInput)\n", port + 1);
                }

                HostPadState next{};
                next.connected = true;
                uint16_t btns = 0xFFFFu;
                const WORD w = xi.Gamepad.wButtons;
                auto mapBtn = [&](WORD xiMask, uint16_t ps2Mask)
                {
                    if ((w & xiMask) != 0u)
                        btns = static_cast<uint16_t>(btns & ~ps2Mask);
                };

                mapBtn(kXiDpadUp, kBtnUp);
                mapBtn(kXiDpadDown, kBtnDown);
                mapBtn(kXiDpadLeft, kBtnLeft);
                mapBtn(kXiDpadRight, kBtnRight);
                mapBtn(kXiA, kBtnCross);
                mapBtn(kXiB, kBtnCircle);
                mapBtn(kXiX, kBtnSquare);
                mapBtn(kXiY, kBtnTriangle);
                mapBtn(kXiLeftShoulder, kBtnL1);
                mapBtn(kXiRightShoulder, kBtnR1);
                mapBtn(kXiLeftThumb, kBtnL3);
                mapBtn(kXiRightThumb, kBtnR3);
                mapBtn(kXiBack, kBtnSelect);
                mapBtn(kXiStart, kBtnStart);

                next.l2Pressure = xi.Gamepad.bLeftTrigger;
                next.r2Pressure = xi.Gamepad.bRightTrigger;
                if (next.l2Pressure >= kTriggerDigitalThreshold)
                    btns = static_cast<uint16_t>(btns & ~kBtnL2);
                if (next.r2Pressure >= kTriggerDigitalThreshold)
                    btns = static_cast<uint16_t>(btns & ~kBtnR2);

                const float lx = std::clamp(static_cast<float>(xi.Gamepad.sThumbLX) / 32767.0f, -1.0f, 1.0f);
                const float ly = -std::clamp(static_cast<float>(xi.Gamepad.sThumbLY) / 32767.0f, -1.0f, 1.0f);
                const float rx = std::clamp(static_cast<float>(xi.Gamepad.sThumbRX) / 32767.0f, -1.0f, 1.0f);
                const float ry = -std::clamp(static_cast<float>(xi.Gamepad.sThumbRY) / 32767.0f, -1.0f, 1.0f);
                applyRadialDeadzone(lx, ly, s.deadzone, next.lx, next.ly);
                applyRadialDeadzone(rx, ry, s.deadzone, next.rx, next.ry);
                next.buttons = btns;
                s.states[port] = next;

                RumbleTarget &rt = s.rumble[port];
                uint16_t wantLow = 0u;
                uint16_t wantHigh = 0u;
                computeHostRumbleLevels(rt.smallMotor, rt.largeMotor, s.rumbleGain, wantLow, wantHigh);
                const bool changed = (wantLow != rt.lastLow || wantHigh != rt.lastHigh);
                const bool refresh = (wantLow != 0u || wantHigh != 0u) &&
                                     (std::chrono::duration_cast<std::chrono::milliseconds>(now - rt.lastSendTime).count() >= 3000);
                if (changed || refresh)
                {
                    XInputVibration vib{wantLow, wantHigh};
                    s.xinput.SetState(static_cast<DWORD>(port), &vib);
                    rt.lastLow = wantLow;
                    rt.lastHigh = wantHigh;
                    rt.lastSendTime = now;
                }
            }
        }
#endif
    }

    void init()
    {
        ControllerManagerState &s = mgr();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.inited)
            return;

        s.deadzone = readStickDeadzone();
        s.rumbleGain = readRumbleGain();
        s.inited = true;

#if defined(_WIN32)
        if (!tryInitSdl(s))
        {
            tryInitXInput(s);
        }
#endif
    }

    void poll()
    {
        ControllerManagerState &s = mgr();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.inited)
            return;

#if defined(_WIN32)
        const auto now = std::chrono::steady_clock::now();
        if (s.sdl.initialized)
        {
            pollSdlLocked(s, now);
        }
        else if (s.xinput.dll)
        {
            pollXInputLocked(s, now);
        }
#endif
    }

    void shutdown()
    {
        ControllerManagerState &s = mgr();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.inited)
            return;

#if defined(_WIN32)
        if (s.sdl.initialized)
        {
            for (int port = 0; port < kMaxPorts; ++port)
            {
                if (s.sdlControllers[port])
                {
                    s.sdl.GameControllerRumble(s.sdlControllers[port], 0u, 0u, 0u);
                    s.sdl.GameControllerClose(s.sdlControllers[port]);
                    s.sdlControllers[port] = nullptr;
                    s.sdlInstanceIds[port] = -1;
                }
            }
            s.sdl.QuitSubSystem(kSdlInitJoystick | kSdlInitGameController);
            FreeLibrary(s.sdl.dll);
            s.sdl = SdlApi{};
        }
        if (s.xinput.dll)
        {
            for (int port = 0; port < kMaxPorts; ++port)
            {
                if (s.xinputConnected[port])
                {
                    XInputVibration vib{0u, 0u};
                    s.xinput.SetState(static_cast<DWORD>(port), &vib);
                    s.xinputConnected[port] = false;
                }
            }
            FreeLibrary(s.xinput.dll);
            s.xinput = XInputApi{};
        }
#endif
        s.states = {};
        s.rumble = {};
        s.inited = false;
    }

    bool readController(int port, HostPadState &outState)
    {
        if (port < 0 || port >= kMaxPorts)
            return false;
        ControllerManagerState &s = mgr();
        std::lock_guard<std::mutex> lock(s.mutex);
        outState = s.states[port];
        return outState.connected;
    }

    void setRumble(int port, uint8_t smallMotor, uint8_t largeMotor)
    {
        if (port < 0 || port >= kMaxPorts)
            return;
        ControllerManagerState &s = mgr();
        std::lock_guard<std::mutex> lock(s.mutex);
        s.rumble[port].smallMotor = smallMotor;
        s.rumble[port].largeMotor = largeMotor;
    }

    void stopAllRumble()
    {
        ControllerManagerState &s = mgr();
        std::lock_guard<std::mutex> lock(s.mutex);
        for (int port = 0; port < kMaxPorts; ++port)
        {
            s.rumble[port].smallMotor = 0u;
            s.rumble[port].largeMotor = 0u;
        }
    }
}
