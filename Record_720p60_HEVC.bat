@echo off
setlocal
title DualAMDRec - 720p60 HEVC Lanczos2 Sharp Downscale (Dual-AMD Capture to iGPU)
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
echo Mode: 720p60 HEVC Quality CQP 20 + 16-tap Lanczos2 sharp downscale (lowest PCIe load)
echo Controls: [F9] Toggle Start/Stop  ^|  [Ctrl+C] Clean Exit
echo.
"%EXE%" --codec hevc --width 1280 --height 720 --filter lanczos --fps 60 --qp 20 --preset quality %*
set "RC=%ERRORLEVEL%"
popd
echo.
if not "%RC%"=="0" (
    echo DualAMDRec exited with error code %RC%.
)
pause
exit /b %RC%
