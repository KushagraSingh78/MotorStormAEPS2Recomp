// MotorStorm: Arctic Edge (PS2/PAL) static recompilation host.
// Version/metadata shared by the hand-written runtime layer.
#pragma once

#define MSAE_PROJECT_NAME "msae_recomp"
#define MSAE_PROJECT_VERSION "0.1.0"
#define MSAE_GAME_TITLE "MotorStorm - Arctic Edge (SCES_555.73, PAL)"

namespace msae
{
    inline constexpr const char *kProjectName = MSAE_PROJECT_NAME;
    inline constexpr const char *kProjectVersion = MSAE_PROJECT_VERSION;
    inline constexpr const char *kGameTitle = MSAE_GAME_TITLE;
}
