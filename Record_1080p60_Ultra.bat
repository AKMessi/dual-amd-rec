@echo off
setlocal
title DualAMDRec - 1080p60 HEVC Ultra Quality CQP 18 (Dual-AMD Capture to iGPU)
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
echo Mode: 1080p60 HEVC Ultra Quality CQP 18 (I=16/P=18, 2-ref, near-lossless)
echo Controls: [F9] Toggle Start/Stop  ^|  [Ctrl+C] Clean Exit
echo.
"%EXE%" --codec hevc --fps 60 --qp 18 --preset quality %*
set "RC=%ERRORLEVEL%"
popd
echo.
if not "%RC%"=="0" (
    echo DualAMDRec exited with error code %RC%.
)
pause
exit /b %RC%
