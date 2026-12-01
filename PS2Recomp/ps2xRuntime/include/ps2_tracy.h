#pragma once

#include <cstdint>

#ifdef TRACY_ENABLE
#include <tracy/Tracy.hpp>
#define PS2_TRACY_ZONE_N(name) ZoneScopedN(name)
#define PS2_TRACY_ZONE_NAMED_N(varname, name, active) ZoneNamedN(varname, name, active)
#define PS2_TRACY_FRAME_MARK() FrameMark
#define PS2_TRACY_FRAME_MARK_NAMED(name) FrameMarkNamed(name)
#define PS2_TRACY_SET_THREAD_NAME(name) tracy::SetThreadName(name)
#else
#define PS2_TRACY_ZONE_N(name)
#define PS2_TRACY_ZONE_NAMED_N(varname, name, active)
#define PS2_TRACY_FRAME_MARK()
#define PS2_TRACY_FRAME_MARK_NAMED(name)
#define PS2_TRACY_SET_THREAD_NAME(name)
#endif

void ps2SetGameThreadWin32Id(uint32_t tid) noexcept;
uint32_t ps2GetGameThreadWin32Id() noexcept;
