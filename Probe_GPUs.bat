@echo off
setlocal
title DualAMDRec - Dual-GPU and AMF Hardware Probe
set "EXE=%~dp0build\bin\DualAMDRec.exe"
if not exist "%EXE%" set "EXE=%~dp0build\bin\Release\DualAMDRec.exe"
if not exist "%EXE%" (
    echo [ERROR] DualAMDRec.exe not found. Run build.ps1 first.
    pause
    exit /b 1
)
"%EXE%" --probe
echo.
pause
