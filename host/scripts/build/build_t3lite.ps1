<#
 T3-lite: clang-cl (x86_64-pc-windows-msvc) build of the aemu host-common pipe layer.
 Produces COFF static libs linkable by lld-link into the T1 qemu-system-x86_64.exe.
 All artifacts stay under work\T3-lite. Source is copied (never patched in place).

 Usage:
   powershell -ExecutionPolicy Bypass -File build_t3lite.ps1
   powershell -ExecutionPolicy Bypass -File build_t3lite.ps1 -Fresh
#>
param(
    [string]$Arch  = 'x64',
    [switch]$Fresh,
    [switch]$SkipConfigure,
    [switch]$SkipBuild
)
$ErrorActionPreference = 'Stop'

$OpenSourceRoot = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $PSScriptRoot))
$WorkParent = if ($env:WSAREBUILD_WORK) { $env:WSAREBUILD_WORK } else { Join-Path (Get-Location) 'work' }
$Root      = if ($env:T3_ROOT) { $env:T3_ROOT } else { Join-Path $WorkParent 'T3-lite' }
$Src       = Join-Path $Root 'aemu36-src'
$BuildDir  = Join-Path $Root 'build'
$LogDir    = Join-Path $Root 'logs'
$Upstream  = if ($env:AEMU_SOURCE_DIR) { $env:AEMU_SOURCE_DIR } else { Join-Path $OpenSourceRoot 'third_party\aemu' }

$LlvmBase = if ($env:LLVM_HOME) { $env:LLVM_HOME } else { 'C:\Program Files\LLVM' }
$VSBase   = if ($env:VS_BASE) { $env:VS_BASE } else { 'C:\Program Files\Microsoft Visual Studio\18\Community' }
$Vcvars   = Join-Path $VSBase 'VC\Auxiliary\Build\vcvars64.bat'
$CMakeExe = if ($env:CMAKE_EXE) { $env:CMAKE_EXE } else { Join-Path $VSBase 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe' }
$NinjaDir = if ($env:NINJA_DIR) { $env:NINJA_DIR } else { Join-Path $VSBase 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja' }

New-Item -ItemType Directory -Force -Path $LogDir | Out-Null

function Invoke-NativeLogged {
    param([string]$Exe, [string[]]$Arguments, [string]$LogFile)
    $old = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
    try { & $Exe @Arguments 2>&1 | Tee-Object -FilePath $LogFile | Out-Null; return $LASTEXITCODE }
    finally { $ErrorActionPreference = $old }
}

if ($Arch -eq 'x64') {
    $LlvmBin = if ($env:LLVM_BIN) { $env:LLVM_BIN } else { Join-Path $LlvmBase 'bin' }
} elseif ($Arch -eq 'arm64') {
    $LlvmBin = if ($env:LLVM_BIN) { $env:LLVM_BIN } else { Join-Path $LlvmBase 'bin' }
    if (-not (Test-Path -LiteralPath $LlvmBin)) {
        # aarch64 LLVM binaries would not run on this x64 host; x64 clang-cl
        # cross-compiles with --target=aarch64-pc-windows-msvc (proven pattern).
        $LlvmBin = if ($env:LLVM_BIN) { $env:LLVM_BIN } else { Join-Path $LlvmBase 'bin' }
        Write-Host 'T3-lite: arm64 LLVM not installed; using x64 clang-cl --target=aarch64 cross' -ForegroundColor Yellow
    }
    $Vcvars   = Join-Path $VSBase 'VC\Auxiliary\Build\vcvarsamd64_arm64.bat'
    $BuildDir = Join-Path $Root 'build-arm64'
} else { throw "Unsupported -Arch '$Arch'" }
if (-not (Test-Path -LiteralPath $LlvmBin)) { throw "LLVM bin not found: $LlvmBin" }
if (-not (Test-Path -LiteralPath $Vcvars))  { throw "vcvars not found: $Vcvars" }
if (-not (Test-Path -LiteralPath $CMakeExe)) { throw "cmake not found: $CMakeExe" }
$ClangCl = Join-Path $LlvmBin 'clang-cl.exe'
Write-Host "T3-lite: Arch=$Arch CC=$ClangCl" -ForegroundColor Cyan

# import vcvars
$setOut = & cmd.exe /c "call `"$Vcvars`" >nul 2>&1 && set" 2>&1
foreach ($line in $setOut) {
    if ($line -match '^([^=]+)=(.*)$') {
        $name = $matches[1]; $value = $matches[2]
        if ($name -notin @('ERRORLEVEL','PROMPT')) { [Environment]::SetEnvironmentVariable($name,$value,'Process') }
    }
}
$env:PATH = "$LlvmBin;$NinjaDir;$env:PATH"
$env:CC  = 'clang-cl.exe'
$env:CXX = 'clang-cl.exe'

# copy source (exclude the mingw build dir)
if ($Fresh -or -not (Test-Path -LiteralPath (Join-Path $Src 'CMakeLists.txt'))) {
    if (Test-Path -LiteralPath $Src) { Remove-Item -LiteralPath $Src -Recurse -Force }
    robocopy $Upstream $Src /E /NFL /NDL /NJH /NJS /NP /R:1 /W:1 /XD build-mingw build install | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "robocopy failed ($LASTEXITCODE)" }
    Write-Host 'T3-lite: source copied' -ForegroundColor Green
}
if ($Fresh -and (Test-Path -LiteralPath $BuildDir)) {
    Remove-Item -LiteralPath $BuildDir -Recurse -Force
    Write-Host 'T3-lite: build dir cleared' -ForegroundColor Green
}

# configure
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
if (-not $SkipConfigure) {
    Write-Host 'T3-lite: cmake configure ...' -ForegroundColor Cyan
    $TargetArg = if ($Arch -eq 'arm64') { ';--target=aarch64-pc-windows-msvc' } else { '' }
    $SysProc   = if ($Arch -eq 'arm64') { 'ARM64' } else { 'AMD64' }
    $cfg = @(
        '-G','Ninja',
        "-DCMAKE_MAKE_PROGRAM=$NinjaDir\ninja.exe",
        "-DCMAKE_C_COMPILER=$ClangCl$TargetArg",
        "-DCMAKE_CXX_COMPILER=$ClangCl$TargetArg",
        "-DCMAKE_SYSTEM_PROCESSOR=$SysProc",
        '-DCMAKE_BUILD_TYPE=Release',
        '-DCMAKE_C_FLAGS=/MD /DNOMINMAX',
        '-DCMAKE_CXX_FLAGS=/MD /DNOMINMAX',
        '-DCMAKE_C_FLAGS_RELEASE=/MD /O2 /Ob2 /DNDEBUG /DNOMINMAX',
        '-DCMAKE_CXX_FLAGS_RELEASE=/MD /O2 /Ob2 /DNDEBUG /DNOMINMAX',
        '-DBUILD_SHARED_LIBS=OFF',
        '-DBUILD_STANDALONE=ON',
        '-DAEMU_COMMON_BUILD_CONFIG=gfxstream',
        '-DENABLE_VKCEREAL_TESTS=OFF',
        "-S$Src", "-B$BuildDir"
    )
    $code = Invoke-NativeLogged -Exe $CMakeExe -Arguments $cfg -LogFile (Join-Path $LogDir 'configure.log')
    if ($code -ne 0) { throw "configure failed ($code); see configure.log" }
}

# build aemu-host-common (pulls aemu-base + logging-base)
if (-not $SkipBuild) {
    Write-Host 'T3-lite: cmake build aemu-host-common ...' -ForegroundColor Cyan
    $code = Invoke-NativeLogged -Exe $CMakeExe -Arguments @('--build', $BuildDir, '--target', 'aemu-host-common') -LogFile (Join-Path $LogDir 'build.log')
    if ($code -ne 0) { Write-Warning "T3-lite: build failed ($code); see build.log" }
    Get-ChildItem -Path $BuildDir -Recurse -Include '*.lib','*.a' -File -ErrorAction SilentlyContinue |
        ForEach-Object { Write-Host ("  LIB: " + $_.FullName) }
}
Write-Host 'T3-lite: done. Artifacts under work\T3-lite (build\, logs\).' -ForegroundColor Green