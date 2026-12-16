# Build the gfxstream backend DLL and static libraries with clang-cl + CMake + Ninja.
# Output defaults to <cwd>/work/gfxstream-build-clangcl (matching build_msvc.ps1 and host/qemu/meson.build).
# Environment overrides:
#   WSAREBUILD_WORK       default work root (default: ./work)
#   GFXSTREAM_SOURCE_DIR  gfxstream source tree (default: <repo>/host/gfxstream)
#   GFXSTREAM_BUILD_DIR   CMake build directory (default: <work>/gfxstream-build-clangcl)
#   LLVM_HOME / LLVM_BIN  LLVM installation (clang-cl expected in LLVM_BIN or LLVM_HOME\bin)
#   VS_BASE               Visual Studio installation root
#   CMAKE_EXE / NINJA_EXE optional tool overrides
param(
    [switch]$Fresh,
    [int]$Jobs = 8
)
$ErrorActionPreference = 'Stop'

$OpenSourceRoot = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $PSScriptRoot))
$WorkParent = if ($env:WSAREBUILD_WORK) { $env:WSAREBUILD_WORK } else { Join-Path (Get-Location) 'work' }
$Src = if ($env:GFXSTREAM_SOURCE_DIR) { $env:GFXSTREAM_SOURCE_DIR } else { Join-Path $OpenSourceRoot 'host\gfxstream' }
$BuildDir = if ($env:GFXSTREAM_BUILD_DIR) { $env:GFXSTREAM_BUILD_DIR } else { Join-Path $WorkParent 'gfxstream-build-clangcl' }
$LlvmHome = if ($env:LLVM_HOME) { $env:LLVM_HOME } else { 'C:\Program Files\LLVM' }
$LlvmBin = if ($env:LLVM_BIN) { $env:LLVM_BIN } else { Join-Path $LlvmHome 'bin' }
$VSBase = if ($env:VS_BASE) { $env:VS_BASE } else { 'C:\Program Files\Microsoft Visual Studio\18\Community' }
$CMakeExe = if ($env:CMAKE_EXE) { $env:CMAKE_EXE } else {
    $c = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($c) { $c.Source } else { Join-Path $VSBase 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe' }
}
$NinjaExe = if ($env:NINJA_EXE) { $env:NINJA_EXE } else {
    $n = Get-Command ninja.exe -ErrorAction SilentlyContinue
    if ($n) { $n.Source } else { Join-Path $VSBase 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe' }
}
$Vcvars = if ($env:VS_VCVARS_BAT) { $env:VS_VCVARS_BAT } else { Join-Path $VSBase 'VC\Auxiliary\Build\vcvars64.bat' }
$ClangCl = Join-Path $LlvmBin 'clang-cl.exe'

if (-not (Test-Path -LiteralPath (Join-Path $Src 'CMakeLists.txt'))) { throw "gfxstream source not found: $Src" }
if (-not (Test-Path -LiteralPath $ClangCl)) { throw "clang-cl not found: $ClangCl (set LLVM_BIN)" }
if (-not (Test-Path -LiteralPath $CMakeExe)) { throw "cmake not found: $CMakeExe (set CMAKE_EXE)" }
if (-not (Test-Path -LiteralPath $NinjaExe)) { throw "ninja not found: $NinjaExe (set NINJA_EXE)" }
if (-not (Test-Path -LiteralPath $Vcvars)) { throw "vcvars64.bat not found: $Vcvars (set VS_BASE)" }

# Import vcvars environment into this process so CMake sees MSVC runtime headers/libs.
$envDump = & cmd.exe /c "call `"$Vcvars`" >nul 2>&1 && set" 2>&1
foreach ($line in $envDump) {
    if ($line -match '^([^=]+)=(.*)$') {
        [Environment]::SetEnvironmentVariable($matches[1], $matches[2], 'Process')
    }
}
$env:PATH = "$LlvmBin;$env:PATH"

if ($Fresh -and (Test-Path -LiteralPath $BuildDir)) {
    Remove-Item -LiteralPath $BuildDir -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

Write-Host "==> configure gfxstream: $Src -> $BuildDir" -ForegroundColor Cyan
$configureArgs = @(
    '-S', $Src, '-B', $BuildDir, '-G', 'Ninja',
    "-DCMAKE_MAKE_PROGRAM=$NinjaExe",
    "-DCMAKE_C_COMPILER=$ClangCl",
    "-DCMAKE_CXX_COMPILER=$ClangCl",
    '-DCMAKE_BUILD_TYPE=Release',
    '-DDEPENDENCY_RESOLUTION=SYSTEM',
    '-DBUILD_STANDALONE=ON',
    '-DENABLE_VKCEREAL_TESTS=OFF',
    '-DVIRGL_RENDERER_UNSTABLE_APIS=ON'
)
& $CMakeExe @configureArgs
if ($LASTEXITCODE -ne 0) { throw "gfxstream configure failed ($LASTEXITCODE)" }

Write-Host '==> build gfxstream_backend (+ static libs)' -ForegroundColor Cyan
& $CMakeExe --build $BuildDir --target gfxstream_backend -- -j $Jobs
if ($LASTEXITCODE -ne 0) { throw "gfxstream build failed ($LASTEXITCODE)" }

$dll = Join-Path $BuildDir 'gfxstream_backend.dll'
$static = Join-Path $BuildDir 'host\gfxstream_backend_static.lib'
Write-Host "DLL: $dll" -ForegroundColor Green
if (Test-Path -LiteralPath $static) { Write-Host "Static backend: $static" -ForegroundColor Green }