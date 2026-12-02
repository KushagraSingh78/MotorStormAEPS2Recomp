@echo off
setlocal EnableExtensions

cd /d "%~dp0"

set "GAME_EXE=msae_recomp\build\Release\msae_recomp.exe"
set "GAME_ELF=game_data\SCES_555.73"

if not exist "%GAME_EXE%" (
    echo [ERROR] Executable not found: %GAME_EXE%
    echo Build Release first:
    echo   cmake --build msae_recomp\build --config Release --target msae_recomp -j 16
    if /I not "%~1"=="--no-pause" pause
    exit /b 1
)

if not exist "%GAME_ELF%" (
    echo [ERROR] Game ELF not found: %GAME_ELF%
    if /I not "%~1"=="--no-pause" pause
    exit /b 1
)

REM Disable all automated input, diff checks, profiling, prototype VU1 probes, and debug logging
set "MSAE_AUTOPAD="
set "MSAE_DECOMP_DIFF="
set "MSAE_VU1_HLE_DIFF="
set "MSAE_VU1_KERN_PROBE="
set "MSAE_VU1_HLE="
set "MSAE_VU1_HLE_CULL="
set "MSAE_VU1_HLE_EMPTY="
set "MSAE_PERF="
set "MSAE_PERF_DETAIL="
set "MSAE_FPS_LOG="
set "MSAE_PAD_LOG="
set "MSAE_INPUT_LOG="

REM Video and frame rate: 3x internal OpenGL, 180 FPS target, 16:9 Hor+ widescreen, borderless fullscreen
set "MSAE_GS_BACKEND=gl"
set "MSAE_RES_SCALE=3"
set "MSAE_MAX_FPS=180"
set "MSAE_TARGET_FPS="
set "MSAE_ASPECT=16:9"
set "MSAE_WINDOW_MODE=borderless"

REM All safe performance optimizations enabled (async VIF1, GPU VU1 HLE A+B, native strips, UBO state, MultiDraw, decomp modules)
REM Note: MSAE_DECOMP_ALL=1 / full MSAE_DECOMP_BUCKETS=1 / MUSIC=1 / VOICES=1 currently stall boot, so keep them off;
REM MSAE_DECOMP_BUCKETS unset lets MSAE_GFX_ENHANCE=1 keep the safe partial render-bucket hooks enabled.
set "MSAE_ASYNC_VIF1=1"
set "MSAE_VU1_HLE_KERNEL=1"
set "MSAE_VU1_HLE_CARD2=1"
set "MSAE_DIRECT_VBO=1"
set "MSAE_GPU_VU1_HLE=1"
set "MSAE_DIRECT_STRIP=1"
set "MSAE_GL_UBO_STATE=1"
set "MSAE_GL_MULTIDRAW=1"
set "MSAE_DECOMP_ALL="
set "MSAE_DECOMP_BUCKETS="
set "MSAE_DECOMP_COLLISION=1"
set "MSAE_DECOMP_CAMERA=1"
set "MSAE_DECOMP_CULLING=1"
set "MSAE_DECOMP_POSTFX=1"
set "MSAE_DECOMP_AUDIO3D=1"
set "MSAE_DECOMP_REVERB=1"
set "MSAE_DECOMP_VOICES=0"
set "MSAE_DECOMP_MUSIC=0"

REM Decomp visual enhancements (16x AF, 1.1x FOV, 1.5x draw distance, radial ghosting disabled)
set "MSAE_GFX_ENHANCE=1"
set "MSAE_FOV_SCALE=1.1"
set "MSAE_FOV_DEG="
set "MSAE_DRAW_DIST_SCALE=1.5"
set "MSAE_EXPOSURE_BIAS=0.95"
set "MSAE_BLOOM_SCALE=0.95"
set "MSAE_ANISO=16"
set "MSAE_MOTION_BLUR=0"

REM Universal controller (SDL2 + XInput + Raylib fallback) and DualShock 2 rumble
set "MSAE_RUMBLE=1"
set "MSAE_RUMBLE_GAIN=1.0"
set "MSAE_STICK_DEADZONE=0.12"

echo ============================================================================
echo  MotorStorm: Arctic Edge - PS2 Recomp (3x 180 FPS Optimized)
echo ============================================================================
echo  Resolution  : 3x Internal OpenGL (MSAE_RES_SCALE=3)
echo  Display     : %MSAE_WINDOW_MODE% (F11 cycles, Alt+Enter toggles)
echo  Aspect      : 16:9 Hor+ Widescreen
echo  Target FPS  : 180 FPS (MSAE_MAX_FPS=180)
echo  Fast Paths  : AsyncVIF1 + GPU VU1 (A+B) + Direct Strip/UBO + DecompAll
echo  Debugging   : Off (no perf/FPS/pad/input/diff logging or PowerShell tee)
echo ============================================================================
echo.

"%GAME_EXE%" "%GAME_ELF%"
set "GAME_EC=%ERRORLEVEL%"

if %GAME_EC% NEQ 0 (
    echo.
    echo [ERROR] Session exited with code %GAME_EC%.
    if /I not "%~1"=="--no-pause" pause
)
exit /b %GAME_EC%
