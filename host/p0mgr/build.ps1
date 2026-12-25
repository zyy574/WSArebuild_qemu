<#
.SYNOPSIS
  p0mgr 一键双目标构建（x64 联调 + arm64 交付 WoA）。

.DESCRIPTION
  直接拼装 MSVC/Windows SDK 环境变量（不调用 vcvarsall/reg），纯 cl/rc/link：
  - 静态 CRT（/MT），无 VC 运行时 DLL 依赖；
  - 清单声明 Common Controls v6 + Per-Monitor-V2（rc 编入）；
  - 产物：bin\x64\p0mgr.exe、bin\arm64\p0mgr.exe、bin\x64\p0mock.exe（宿主工具）。

.PARAMETER Target
  all（默认）/ x64 / arm64

.PARAMETER Mock
  仅构建 mock（调试用）

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File build.ps1
  powershell -ExecutionPolicy Bypass -File build.ps1 -Target arm64
#>
param(
    [ValidateSet('all', 'x64', 'arm64')]
    [string]$Target = 'all',
    [switch]$Mock
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$src = Join-Path $root 'src'
$mockDir = Join-Path $root 'mock'
$binRoot = Join-Path $root 'bin'
$objRoot = Join-Path $root 'obj'

function Write-Step($msg) { Write-Host "==> $msg" -ForegroundColor Cyan }

# ---- 定位 VS（含 arm64 库的 MSVC） ----
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw "找不到 vswhere.exe：$vswhere" }
$installs = & $vswhere -all -products * -format json | ConvertFrom-Json

$msvcRoot = $null
foreach ($ins in $installs) {
    $toolsRoot = Join-Path $ins.installationPath 'VC\Tools\MSVC'
    if (-not (Test-Path $toolsRoot)) { continue }
    foreach ($v in (Get-ChildItem $toolsRoot -Directory | Sort-Object Name -Descending)) {
        if ((Test-Path (Join-Path $v.FullName 'lib\arm64')) -and (Test-Path (Join-Path $v.FullName 'lib\x64'))) {
            $msvcRoot = $v.FullName
            break
        }
    }
    if ($msvcRoot) { break }
}
if (-not $msvcRoot) { throw '找不到含 arm64+x64 库的 MSVC 工具集' }

# ---- Windows SDK（取 Include 下最高版本） ----
$sdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10"
$sdkVer = (Get-ChildItem (Join-Path $sdkRoot 'Include') -Directory | Sort-Object Name -Descending |
    Where-Object { Test-Path (Join-Path $sdkRoot "Lib\$($_.Name)\um\arm64") } | Select-Object -First 1).Name
if (-not $sdkVer) { throw '找不到带 arm64 库的 Windows SDK' }

Write-Step "MSVC: $msvcRoot"
Write-Step "SDK : $sdkRoot $sdkVer"

$imguiDir = Join-Path $root 'third_party\imgui'
$imguiBackends = Join-Path $imguiDir 'backends'
$commonFlags = @('/nologo', '/std:c++20', '/EHsc', '/MT', '/O2', '/W3', '/utf-8', '/DUNICODE', '/D_UNICODE',
    '/D_WIN32_WINNT=0x0A00', '/DWIN32_LEAN_AND_MEAN', '/DNOMINMAX', "/I`"$src`"", "/I`"$imguiDir`"",
    "/I`"$imguiBackends`"")
$winLibs = 'kernel32.lib user32.lib gdi32.lib comctl32.lib shell32.lib ole32.lib oleaut32.lib advapi32.lib ' +
'comdlg32.lib ws2_32.lib uuid.lib d3d11.lib dxgi.lib d3dcompiler.lib windowscodecs.lib psapi.lib'

$uiSrc = @('common.cpp', 'json.cpp', 'ipc.cpp', 'serial.cpp', 'ctl.cpp', 'agent.cpp', 'amhelper.cpp', 'browser.cpp', 'files.cpp', 'catalog.cpp',
    'shortcut.cpp', 'launcher.cpp', 'engine.cpp', 'ui.cpp', 'main.cpp') | ForEach-Object { Join-Path $src $_ }
$imguiSrc = @((Join-Path $imguiDir 'imgui.cpp'), (Join-Path $imguiDir 'imgui_draw.cpp'),
    (Join-Path $imguiDir 'imgui_tables.cpp'), (Join-Path $imguiDir 'imgui_widgets.cpp'),
    (Join-Path $imguiBackends 'imgui_impl_win32.cpp'), (Join-Path $imguiBackends 'imgui_impl_dx11.cpp'))
$uiSrc = $uiSrc + $imguiSrc
$mockSrc = @((Join-Path $mockDir 'mock.cpp'), (Join-Path $src 'common.cpp'), (Join-Path $src 'json.cpp'),
    (Join-Path $src 'ipc.cpp'))
$setupSrc = @((Join-Path $src 'portable_setup.cpp'), (Join-Path $src 'common.cpp'), (Join-Path $src 'json.cpp'))

function New-EnvBlock([string]$arch) {
    $toolDir = Join-Path $msvcRoot "bin\Hostx64\$arch"
    $hostToolDir = Join-Path $msvcRoot 'bin\Hostx64\x64'
    # rc/link 等用宿主 x64 版（SDK 的 arm64 rc.exe 是 ARM 二进制，x64 上跑不了）
    $sdkBinHost = Join-Path $sdkRoot "bin\$sdkVer\x64"
    $inc = @(
        (Join-Path $msvcRoot 'include'),
        (Join-Path $sdkRoot "Include\$sdkVer\ucrt"),
        (Join-Path $sdkRoot "Include\$sdkVer\shared"),
        (Join-Path $sdkRoot "Include\$sdkVer\um"),
        (Join-Path $sdkRoot "Include\$sdkVer\winrt")
    ) -join ';'
    $lib = @(
        (Join-Path $msvcRoot "lib\$arch"),
        (Join-Path $sdkRoot "Lib\$sdkVer\ucrt\$arch"),
        (Join-Path $sdkRoot "Lib\$sdkVer\um\$arch")
    ) -join ';'
    $path = @($toolDir, $sdkBinHost, $hostToolDir) -join ';'
    return @(
        ('set "PATH=' + $path + ';%PATH%"'),
        ('set "INCLUDE=' + $inc + '"'),
        ('set "LIB=' + $lib + '"'),
        'set "VSLANG=1033"'
    )
}

function Invoke-Build([string]$arch) {
    $outDir = Join-Path $binRoot $arch
    $objDir = Join-Path $objRoot $arch
    New-Item -ItemType Directory -Force -Path $outDir, $objDir | Out-Null
    $bat = Join-Path $objDir 'build.cmd'
    $srcList = ($uiSrc | ForEach-Object { '"' + $_ + '"' }) -join ' '
    $mockList = ($mockSrc | ForEach-Object { '"' + $_ + '"' }) -join ' '
    $setupList = ($setupSrc | ForEach-Object { '"' + $_ + '"' }) -join ' '
    $exe = Join-Path $outDir 'p0mgr.exe'
    $setupExe = Join-Path $outDir 'WSArebuildSetup.exe'
    $res = Join-Path $objDir 'p0mgr.res'
    $machine = if ($arch -eq 'arm64') { 'ARM64' } else { 'X64' }
    $mockExe = Join-Path $outDir 'p0mock.exe'

    $lines = @('@echo off', 'setlocal') + (New-EnvBlock $arch) + @(
        ('rc /nologo /fo "' + $res + '" "' + (Join-Path $src 'p0mgr.rc') + '" || exit /b 10'),
        ('cl ' + ($commonFlags -join ' ') + ' ' + $srcList + ' /Fo"' + $objDir + '\\" /link /SUBSYSTEM:WINDOWS ' +
            '/MACHINE:' + $machine + ' /OUT:"' + $exe + '" "' + $res + '" ' + $winLibs + ' || exit /b 11'),
        ('cl ' + ($commonFlags -join ' ') + ' ' + $setupList + ' /Fo"' + $objDir + '\\" /link /SUBSYSTEM:WINDOWS ' +
            '/MACHINE:' + $machine + ' /OUT:"' + $setupExe + '" ' + $winLibs + ' || exit /b 13')
    )
    if ($arch -eq 'x64') {
        $lines += ('cl ' + ($commonFlags -join ' ') + ' ' + $mockList + ' /Fo"' + $objDir + '\\" /link ' +
            '/SUBSYSTEM:CONSOLE /MACHINE:X64 /OUT:"' + $mockExe + '" ' + $winLibs + ' || exit /b 12')
    }
    $lines += 'exit /b 0'
    Set-Content -Path $bat -Value $lines -Encoding ASCII

    Write-Step "[$arch] 编译中 → $exe"
    $out = & cmd.exe /c "`"$bat`" 2>&1"
    $code = $LASTEXITCODE
    $out | ForEach-Object { Write-Host "  $_" }
    if ($code -ne 0) { throw "[$arch] 构建失败，退出码 $code" }
    if (-not (Test-Path $exe)) { throw "[$arch] 未产出 $exe" }
    Write-Host ("  OK  {0} ({1:N1} KB)" -f $exe, ((Get-Item $exe).Length / 1KB)) -ForegroundColor Green
    # §44: ship the guest helper dex beside the exe (manager deploys it at attach)
    $dexSrc = Join-Path (Split-Path $root -Parent) 'amhelper\p0am.dex'
    if (Test-Path $dexSrc) {
        Copy-Item $dexSrc (Join-Path $outDir 'p0am.dex') -Force
        Write-Host ("  OK  p0am.dex -> {0}" -f $outDir) -ForegroundColor Green
    } else {
        Write-Host "  WARN p0am.dex missing at $dexSrc (build amhelper first; manager will keep serial paths)" -ForegroundColor Yellow
    }
}

function New-GlyphHeader {
    # 扫描 src 下所有源码/头文件，把出现的每个非 ASCII 字符以 UTF-8 字节转义写入
    # src\ui_glyphs.generated.h，供 ImGui 字体子集补全（常用 2500 字表缺少部分用字）。
    $chars = New-Object 'System.Collections.Generic.HashSet[string]'
    foreach ($f in (Get-ChildItem -Path $src -File | Where-Object { $_.Extension -in '.cpp', '.h' })) {
        $txt = [System.IO.File]::ReadAllText($f.FullName, [System.Text.Encoding]::UTF8)
        foreach ($ch in $txt.ToCharArray()) {
            if ([int]$ch -ge 0x80) { [void]$chars.Add([string]$ch) }
        }
    }
    $sb = New-Object System.Text.StringBuilder
    [void]$sb.Append("#pragma once`n// auto-generated by build.ps1: every non-ASCII char used in src/* (UTF-8 bytes escaped)`nstatic const char kP0UiExtraGlyphs[] =`n    `"")
    foreach ($ch in $chars) {
        $bytes = [System.Text.Encoding]::UTF8.GetBytes($ch)
        foreach ($b in $bytes) { [void]$sb.Append(("\x{0:X2}" -f $b)) }
    }
    [void]$sb.Append("`";`n")
    $hdr = Join-Path $src 'ui_glyphs.generated.h'
    [System.IO.File]::WriteAllText($hdr, $sb.ToString(), [System.Text.Encoding]::ASCII)
    Write-Host "  glyph subset: $($chars.Count) non-ASCII chars -> $hdr"
}

Write-Step "工程根：$root"
New-GlyphHeader
if ($Mock) {
    Invoke-Build 'x64'
} else {
    if ($Target -eq 'all' -or $Target -eq 'x64') { Invoke-Build 'x64' }
    if ($Target -eq 'all' -or $Target -eq 'arm64') { Invoke-Build 'arm64' }
}

Write-Step '完成。产物：'
Get-ChildItem -Path $binRoot -Recurse -Include *.exe | ForEach-Object {
    Write-Host ("  {0}  ({1:N1} KB)" -f $_.FullName, ($_.Length / 1KB))
}
