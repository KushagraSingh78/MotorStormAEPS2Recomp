#ifndef PS2_PAD_HOST_H
#define PS2_PAD_HOST_H

#include <cstdint>

namespace ps2_pad_host
{
    struct HostPadState
    {
        bool connected = false;
        uint16_t buttons = 0xFFFFu; // PS2 active-low bitmask
        uint8_t rx = 0x80u;
        uint8_t ry = 0x80u;
        uint8_t lx = 0x80u;
        uint8_t ly = 0x80u;
        uint8_t l2Pressure = 0u;
        uint8_t r2Pressure = 0u;
    };

    void init();
    void poll();
    void shutdown();

    bool readController(int port, HostPadState &outState);
    void setRumble(int port, uint8_t smallMotor, uint8_t largeMotor);
    void stopAllRumble();
}

#endif
