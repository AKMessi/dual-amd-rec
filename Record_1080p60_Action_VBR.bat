@echo off
setlocal
title DualAMDRec - 1080p60 HEVC Fast-Action / Racing VBR 28M + VBAQ (Dual-AMD Capture to iGPU)
set "EXE=%~dp0DualAMDRec.exe"
if not exist "%EXE%" set "EXE=%~dp0build\bin\DualAMDRec.exe"
if not exist "%EXE%" set "EXE=%~dp0build\bin\Release\DualAMDRec.exe"
if not exist "%EXE%" (
    echo [ERROR] DualAMDRec.exe not found. Place DualAMDRec.exe next to this .bat or run build.ps1 first.
    pause
    exit /b 1
)
set "OUT_DIR=%DUALAMDREC_OUT%"
if "%OUT_DIR%"=="" set "OUT_DIR=%~dp0recordings"
if not exist "%OUT_DIR%" mkdir "%OUT_DIR%"
if not exist "%OUT_DIR%" (
    echo [ERROR] Could not access or create output folder "%OUT_DIR%".
    pause
    exit /b 1
)
pushd "%OUT_DIR%"
echo Output folder: %CD%
echo Mode: 1080p60 HEVC Fast-Action VBR 28 Mbps (Peak 42 Mbps) + VBAQ [speed preset - max 75fps Vega 8 headroom]
echo Controls: [F9] Toggle Start/Stop  ^|  [Ctrl+C] Clean Exit
echo.
"%EXE%" --codec hevc --fps 60 --bitrate 28000 --preset speed %*
set "RC=%ERRORLEVEL%"
popd
echo.
if not "%RC%"=="0" (
    echo DualAMDRec exited with error code %RC%.
)
pause
exit /b %RC%
