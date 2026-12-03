#pragma once

#include "ps2_runtime.h"

#include <cstdint>
#include <vector>

namespace msae::decomp::menuui
{
    bool isEnabled();

    struct MenuItemBox
    {
        float minX = 0.0f;
        float minY = 0.0f;
        float maxX = 0.0f;
        float maxY = 0.0f;
        bool valid = false;

        float area() const
        {
            if (!valid || maxX <= minX || maxY <= minY)
                return 0.0f;
            return (maxX - minX) * (maxY - minY);
        }
    };

    struct MenuHitCandidate
    {
        int32_t itemIndex = -1;
        MenuItemBox box{};
    };

    // Pure unit-testable hit-testing helper in GS screen coordinates.
    int32_t hitTestMenuBoxes(const std::vector<MenuHitCandidate> &candidates,
                             float gsX,
                             float gsY,
                             float padding = 3.0f);

    // Pure unit-testable pulse timer step matching SCES_555.73 (0x1CD5B8) 1:1.
    void stepMenuPulseTimer(float &val, float &step);

    // Register native Menu/UI engine hooks on PS2Runtime when
    // MSAE_DECOMP_MENU_UI (or MSAE_DECOMP_ALL=1) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::menuui
