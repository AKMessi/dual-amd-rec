param(
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
Set-Location $root

# 1. Load MSVC 2022 + Windows 11 SDK + CMake + Ninja environment
$localEnv = Join-Path $env:LOCALAPPDATA 'Programs\MSVC2022\vcvars64.ps1'
$vswhere  = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$useVsGen = $false

if (Test-Path $vswhere) {
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
    if ($vsPath) {
        $useVsGen = $true
    }
}

if (-not $useVsGen) {
    if (Test-Path $localEnv) {
        . $localEnv
    } elseif (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
        throw "MSVC 2022 toolchain not found. Expected $localEnv or Visual Studio 2022."
    }
}

if ($Clean -and (Test-Path (Join-Path $root 'build'))) {
    Remove-Item -Recurse -Force (Join-Path $root 'build')
}

if ($useVsGen) {
    Write-Host '[DualAMDRec] Configuring with Visual Studio 2022 generator...'
    cmake -B build -G "Visual Studio 17 2022" -A x64
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    Write-Host '[DualAMDRec] Building Release...'
    cmake --build build --config Release
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    $exe = Join-Path $root 'build\bin\Release\DualAMDRec.exe'
} else {
    Write-Host '[DualAMDRec] Configuring with Ninja + MSVC 2022...'
    cmake -B build -G Ninja '-DCMAKE_BUILD_TYPE=Release' '-DCMAKE_CXX_COMPILER=cl'
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    Write-Host '[DualAMDRec] Building Release...'
    cmake --build build --config Release
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    $exe = Join-Path $root 'build\bin\DualAMDRec.exe'
}

Write-Host "[DualAMDRec] Build succeeded: $exe"
