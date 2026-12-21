# 编译/运行 BUG-01 回归单测（test_serial_parse.cpp + common.cpp），不依赖 GUI/串口。
# 用法：pwsh -File tests\build_unit_tests.ps1 [-Run]
param([switch]$Run)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot     # p0mgr 目录
$src = Join-Path $root 'src'
$outDir = Join-Path $PSScriptRoot 'build'

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw "vswhere.exe not found: $vswhere" }
$msvcRoot = $null
foreach ($ins in (& $vswhere -all -products * -format json | ConvertFrom-Json)) {
    $toolsRoot = Join-Path $ins.installationPath 'VC\Tools\MSVC'
    if (-not (Test-Path $toolsRoot)) { continue }
    foreach ($v in (Get-ChildItem $toolsRoot -Directory | Sort-Object Name -Descending)) {
        if (Test-Path (Join-Path $v.FullName 'lib\x64')) { $msvcRoot = $v.FullName; break }
    }
    if ($msvcRoot) { break }
}
if (-not $msvcRoot) { throw 'MSVC x64 toolset not found' }

$sdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10"
$sdkVer = (Get-ChildItem (Join-Path $sdkRoot 'Include') -Directory | Sort-Object Name -Descending |
    Where-Object { Test-Path (Join-Path $sdkRoot "Lib\$($_.Name)\um\x64") } | Select-Object -First 1).Name
if (-not $sdkVer) { throw 'Windows SDK x64 libs not found' }

New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$exe = Join-Path $outDir 'test_serial_parse.exe'
$bat = Join-Path $outDir 'build.cmd'
$inc = @(
    (Join-Path $msvcRoot 'include'),
    (Join-Path $sdkRoot "Include\$sdkVer\ucrt"),
    (Join-Path $sdkRoot "Include\$sdkVer\shared"),
    (Join-Path $sdkRoot "Include\$sdkVer\um")
) -join ';'
$lib = @(
    (Join-Path $msvcRoot 'lib\x64'),
    (Join-Path $sdkRoot "Lib\$sdkVer\ucrt\x64"),
    (Join-Path $sdkRoot "Lib\$sdkVer\um\x64")
) -join ';'
$path = @((Join-Path $msvcRoot 'bin\Hostx64\x64'), (Join-Path $sdkRoot "bin\$sdkVer\x64")) -join ';'
$testCpp = Join-Path $PSScriptRoot 'test_serial_parse.cpp'
$commonCpp = Join-Path $src 'common.cpp'
$serialCpp = Join-Path $src 'serial.cpp'
$ipcCpp = Join-Path $src 'ipc.cpp'
$lines = @(
    '@echo off',
    'setlocal',
    ('set "PATH=' + $path + ';%PATH%"'),
    ('set "INCLUDE=' + $inc + '"'),
    ('set "LIB=' + $lib + '"'),
    ('cl /nologo /std:c++20 /EHsc /MT /O2 /W3 /utf-8 /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 ' +
        '/DWIN32_LEAN_AND_MEAN /DNOMINMAX /I"' + $src + '" "' + $testCpp + '" "' + $commonCpp + '" "' +
        $serialCpp + '" "' + $ipcCpp + '" ' +
        '/Fo"' + $outDir + '\\" /Fe"' + $exe + '" /link kernel32.lib user32.lib shell32.lib advapi32.lib ' +
        'ole32.lib ws2_32.lib uuid.lib || exit /b 1'),
    'exit /b 0'
)
Set-Content -Path $bat -Value $lines -Encoding ASCII
& cmd.exe /c "`"$bat`" 2>&1" | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) { throw "unit test build failed ($LASTEXITCODE)" }
Write-Host "OK $exe"
if ($Run) {
    & $exe
    exit $LASTEXITCODE
}