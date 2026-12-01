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

set "LOG_FILE=logs\msae_2x120_%TS%.log"
set "INPUT_LOG_FILE=logs\msae_2x120_%TS%_inputs.log"

REM Clear automated input so controller/keyboard are purely manual
set "MSAE_AUTOPAD="

REM Video and frame rate: 2x internal resolution, 120 FPS target, 16:9 widescreen.
REM MSAE_MAX_FPS drives the host pacer, the virtual VBlank (120 Hz) and the guest
REM 30 FPS alarm unlock; 0 would mean uncapped. It overrides the older
REM MSAE_TARGET_FPS variable, which is deliberately not set here.
set "MSAE_GS_BACKEND=gl"
set "MSAE_RES_SCALE=2"
set "MSAE_MAX_FPS=120"
set "MSAE_TARGET_FPS="
set "MSAE_ASPECT=16:9"
REM Run VIF1 DMA chains (VU1 + GS submission) on a worker thread that overlaps
REM the EE, like the real DMAC. Set to 0 to restore the synchronous path.
set "MSAE_ASYNC_VIF1=1"

REM Universal controller (SDL2 + XInput + Raylib fallback) and DualShock 2 rumble
set "MSAE_RUMBLE=1"
set "MSAE_RUMBLE_GAIN=1.0"
set "MSAE_STICK_DEADZONE=0.12"

REM Diagnostics and input monitoring logs
set "MSAE_FPS_LOG=1"
set "MSAE_PAD_LOG=1"
set "MSAE_INPUT_LOG=1"

echo ============================================================================
echo  MotorStorm: Arctic Edge - PS2 Recomp
echo ============================================================================
echo  Mode        : Manual Controller + Keyboard (Xbox / PS4 / PS5 / Switch / HID)
echo  Resolution  : 2x Internal OpenGL (MSAE_RES_SCALE=2)
echo  Aspect      : 16:9 Hor+ Widescreen (1280x720 window)
echo  Target FPS  : 120 FPS (MSAE_MAX_FPS=120, host pacer + 120 Hz VBlank)
echo  Rumble      : Enabled (gain=1.0, deadzone=0.12)
echo  Full Log    : %LOG_FILE%
echo  Input Log   : %INPUT_LOG_FILE%
echo ============================================================================
echo  If 120 FPS looks uneven, the renderer is the limit, not the limiter:
echo  watch the [fps] lines in the log. Race clock must still run at 1:1.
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
