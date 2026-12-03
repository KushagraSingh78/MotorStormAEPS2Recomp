#ifndef PS2_MOUSE_HOST_H
#define PS2_MOUSE_HOST_H

#include <cstdint>

namespace ps2_mouse_host
{
    enum class CursorMode : uint8_t
    {
        Normal = 0,
        Hidden = 1,
        Locked = 2
    };

    struct HostMouseSnapshot
    {
        float windowX = 0.0f;
        float windowY = 0.0f;
        float normX = 0.5f;
        float normY = 0.5f;
        float gsX = 256.0f;
        float gsY = 256.0f;
        bool insideViewport = false;
        bool windowFocused = false;
        bool leftDown = false;
        bool rightDown = false;
        bool middleDown = false;
    };

    void pollOnRenderThread();
    void setPresentViewport(float dstX, float dstY, float dstW, float dstH, float dispW, float dispH,
                            float presentW = 0.0f, float presentH = 0.0f);
    void setHostLogicalSize(float logicalW, float logicalH);
    void setActiveDisplayAspect(float aspect);
    float getActiveDisplayAspect();

    HostMouseSnapshot readSnapshot();
    void consumeMouseDelta(float &outDx, float &outDy);
    float consumeWheelDelta();
    void consumeClickEdges(bool &outLeftClicked, bool &outRightClicked);
    bool consumeMouseMoved();

    void setDesiredCursorMode(CursorMode mode);
    void setMenuActive(bool active);
    bool isMenuActive();
    void setStartScreenActive(bool active);
    bool isStartScreenActive();
    void setPauseMenuActive(bool active);
    bool isPauseMenuActive();

    void injectMenuPadPulse(uint16_t padMask, int durationMs = 65);
    uint16_t consumeInjectedPadMask();

    void setLastPadButtons(uint16_t activeHighMask);
    uint16_t getLastPadButtons();

    void reset();
} // namespace ps2_mouse_host

#endif // PS2_MOUSE_HOST_H
