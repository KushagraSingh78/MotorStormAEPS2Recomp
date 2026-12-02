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

if not exist "logs" mkdir "logs"

for /f %%i in ('powershell -NoProfile -Command "Get-Date -Format yyyyMMdd_HHmmss"') do set "TS=%%i"
if not defined TS set "TS=session"

set "LOG_FILE=logs\msae_3x120_%TS%.log"
set "INPUT_LOG_FILE=logs\msae_3x120_%TS%_inputs.log"

REM Clear automated input so controller/keyboard are purely manual
set "MSAE_AUTOPAD="

REM Video and frame rate: 3x internal resolution, 120 FPS target, 16:9 widescreen.
set "MSAE_GS_BACKEND=gl"
set "MSAE_RES_SCALE=3"
set "MSAE_MAX_FPS=120"
set "MSAE_TARGET_FPS="
set "MSAE_ASPECT=16:9"
set "MSAE_ASYNC_VIF1=1"
REM Display mode: borderless (default), fullscreen, or windowed (F11 cycles, Alt+Enter toggles)
set "MSAE_WINDOW_MODE=borderless"

REM Clean-room decomp enhancements (default exposure/bloom/draw distance, 16x AF, 1.1x FOV)
set "MSAE_DECOMP_DIFF="
set "MSAE_GFX_ENHANCE=1"
set "MSAE_FOV_SCALE=1.1"
set "MSAE_FOV_DEG="
set "MSAE_DRAW_DIST_SCALE=1.5"
set "MSAE_EXPOSURE_BIAS=0.95"
set "MSAE_BLOOM_SCALE=0.95"
set "MSAE_ANISO=16"
REM Set to 0 to disable high-speed radial motion blur / ghosting
set "MSAE_MOTION_BLUR=0"

REM VU1 HLE, Direct VBO, and Card 5 native collision fast paths
set "MSAE_VU1_HLE_KERNEL=1"
set "MSAE_VU1_HLE_CARD2=1"
set "MSAE_DIRECT_VBO=1"
set "MSAE_DECOMP_COLLISION=1"

REM Universal controller (SDL2 + XInput + Raylib fallback) and DualShock 2 rumble
set "MSAE_RUMBLE=1"
set "MSAE_RUMBLE_GAIN=1.0"
set "MSAE_STICK_DEADZONE=0.12"

REM Diagnostics and input monitoring logs
set "MSAE_FPS_LOG=1"
set "MSAE_PAD_LOG=1"
set "MSAE_INPUT_LOG=1"

echo ============================================================================
echo  MotorStorm: Arctic Edge - PS2 Recomp (3x 120 FPS Enhanced)
echo ============================================================================
echo  Mode        : Manual Controller + Keyboard (Xbox / PS4 / PS5 / Switch / HID)
echo  Resolution  : 3x Internal OpenGL (MSAE_RES_SCALE=3)
echo  Display     : %MSAE_WINDOW_MODE% (F11 cycles, Alt+Enter toggles)
echo  Aspect      : 16:9 Hor+ Widescreen
echo  Target FPS  : 120 FPS (MSAE_MAX_FPS=120, host pacer + 120 Hz VBlank)
echo  Enhancements: FOV=1.1x, DrawDist=1.5x, Exposure=0.95, Bloom=0.95, Aniso=16x, MotionBlur=%MSAE_MOTION_BLUR%
echo  Fast Paths  : VU1 HLE (A+B) + Direct VBO + Native Collision
echo  Rumble      : Enabled (gain=1.0, deadzone=0.12)
echo  Full Log    : %LOG_FILE%
echo  Input Log   : %INPUT_LOG_FILE%
echo ============================================================================
echo.

powershell -NoProfile -Command "$ErrorActionPreference='Continue'; & '.\%GAME_EXE%' '.\%GAME_ELF%' 2>&1 | ForEach-Object { if ($_ -is [System.Management.Automation.ErrorRecord]) { $_.Exception.Message } else { $_ } } | Tee-Object -FilePath '%LOG_FILE%'; exit $LASTEXITCODE"
set "GAME_EC=%ERRORLEVEL%"

if exist "%LOG_FILE%" (
    findstr /R /C:"^\[pad" /C:"^\[input\]" "%LOG_FILE%" > "%INPUT_LOG_FILE%"
)

echo.
echo ============================================================================
echo  Session finished (exit code: %GAME_EC%)
echo  Full log saved to : %LOG_FILE%
echo  Input replay log  : %INPUT_LOG_FILE%
echo  Share the logs above if you hit an issue so your exact inputs can be replayed.
echo ============================================================================
if /I not "%~1"=="--no-pause" pause
exit /b %GAME_EC%
