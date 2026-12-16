# =============================================================================
# build_deps_arm64.ps1 -- T2 arm64 sysroot (M2 of docs/P0-arm64-Windows-port-plan)
# Cross-builds the CMake-based deps for aarch64-windows-msvc with CL arm64
# (vcvarsx86_arm64) + Ninja, /MT static CRT, into sysroot-arm64\ (x64 sysroot
# untouched). Sibling of build_deps.ps1; that file is not modified.
#
# This slice: zlib, libpng, lz4, pcre2 (JIT OFF), libffi (ports-arm64),
# pixman (ports-arm64, generic C paths), libxml2 (ports/).
# glib: meson cross (cross-aarch64-windows-msvc.txt) on top of libffi+pcre2
# arm64; -SkipGlib / -OnlyGlib switches added for iteration.
#
# Usage: pwsh -NoProfile -ExecutionPolicy Bypass -File build_deps_arm64.ps1
# =============================================================================
param(
  [string]$T2Root = "F:\WorkBuddy\WSArebuild\MSVC-PATH-TICKETS\work\T2",
  [switch]$KeepBuild,
  [switch]$SkipGlib,
  [switch]$OnlyGlib
)

$ErrorActionPreference = "Stop"
$ProgressPreference    = "SilentlyContinue"

$VcVars  = "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsx86_arm64.bat"
$Sysroot = Join-Path $T2Root "sysroot-arm64"
$Build   = Join-Path $T2Root "build-arm64"
$Logs    = Join-Path $T2Root "logs-arm64"
$Src     = Join-Path $T2Root "src"
$SysFwd  = $Sysroot -replace '\\','/'

foreach ($p in @($Build,$Logs,$Sysroot,(Join-Path $Sysroot "include"),(Join-Path $Sysroot "lib"),(Join-Path $Sysroot "lib\pkgconfig"))) {
  New-Item -ItemType Directory -Force -Path $p | Out-Null
}
function Log([string]$m) { Write-Host "[T2-arm64] $m" }

function Import-VcEnv {
  $dump = cmd /c ('call "{0}" >nul 2>&1 && set' -f $VcVars)
  if ($LASTEXITCODE -ne 0) { throw "vcvarsx86_arm64.bat failed" }
  foreach ($line in $dump) {
    if ($line -match '^[A-Za-z_][A-Za-z0-9_()]*=(.*)$') {
      $n = $line.Substring(0, $line.IndexOf('='))
      $v = $line.Substring($line.IndexOf('=') + 1)
      [Environment]::SetEnvironmentVariable($n, $v, 'Process')
    }
  }
  Log "cl = $((Get-Command cl.exe).Source)"
}
function RunLogged {
  param([string]$Name, [string[]]$Cmd, [string]$LogFile)
  $exe  = $Cmd[0]
  $rest = if ($Cmd.Count -gt 1) { $Cmd[1..($Cmd.Count-1)] } else { @() }
  $out  = & $exe @rest 2>&1 | Tee-Object -FilePath $LogFile
  if ($LASTEXITCODE -ne 0) {
    $out | Select-Object -Last 30 | ForEach-Object { Write-Host "    $_" }
    throw "$Name failed (exit=$LASTEXITCODE), log: $LogFile"
  }
  return $out
}
$CommonCMakeArgs = @(
  "-G","Ninja",
  "-DCMAKE_BUILD_TYPE=Release",
  "-DCMAKE_SYSTEM_NAME=Windows",
  "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded",
  "-DCMAKE_POLICY_DEFAULT_CMP0091=NEW",
  "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
  "-DCMAKE_INSTALL_PREFIX=$SysFwd"
)
function Reset-BuildDir([string]$name) {
  $b = Join-Path $Build $name
  if (-not $KeepBuild) { Remove-Item -LiteralPath $b -Recurse -Force -ErrorAction SilentlyContinue }
  New-Item -ItemType Directory -Force -Path $b | Out-Null
  return $b
}
function Build-CMakeDep([string]$name, [string]$srcDir, [string[]]$extra) {
  $b = Reset-BuildDir $name
  $cfg = @("cmake.exe","-S",$srcDir,"-B",$b) + $CommonCMakeArgs + $extra
  RunLogged "$name configure" $cfg (Join-Path $Logs "$name-configure.log") | Out-Null
  RunLogged "$name build"     @("cmake.exe","--build",$b) (Join-Path $Logs "$name-build.log") | Out-Null
  RunLogged "$name install"   @("cmake.exe","--install",$b) (Join-Path $Logs "$name-install.log") | Out-Null
  Log "$name OK"
}

Import-VcEnv

if (-not $OnlyGlib) {
Log "== zlib 1.3.1 =="
$b = Reset-BuildDir "zlib"
$cfg = @("cmake.exe","-S",(Join-Path $Src "zlib-1.3.1"),"-B",$b) + $CommonCMakeArgs + @(
  "-DBUILD_SHARED_LIBS=OFF","-DZLIB_BUILD_EXAMPLES=OFF")
RunLogged "zlib configure" $cfg (Join-Path $Logs "zlib-configure.log") | Out-Null
RunLogged "zlib build" @("cmake.exe","--build",$b,"--target","zlibstatic") (Join-Path $Logs "zlib-build.log") | Out-Null
Copy-Item (Join-Path $b "zlibstatic.lib") (Join-Path $Sysroot "lib\zlib.lib") -Force
Copy-Item (Join-Path $Src "zlib-1.3.1\zlib.h") (Join-Path $Sysroot "include\zlib.h") -Force
Copy-Item (Join-Path $b "zconf.h")              (Join-Path $Sysroot "include\zconf.h") -Force
Log "zlib OK"

Log "== libpng 1.6.44 =="
Build-CMakeDep "libpng" (Join-Path $Src "libpng-1.6.44") @(
  "-DPNG_SHARED=OFF","-DPNG_STATIC=ON","-DPNG_TESTS=OFF","-DPNG_TOOLCHAIN_BUILD=OFF",
  "-DZLIB_ROOT=$SysFwd","-DCMAKE_PREFIX_PATH=$SysFwd")
Copy-Item (Join-Path $Sysroot "lib\libpng16_static.lib") (Join-Path $Sysroot "lib\libpng16.lib") -Force -ErrorAction SilentlyContinue

Log "== lz4 1.10.0 =="
Build-CMakeDep "lz4" (Join-Path $Src "lz4-1.10.0\build\cmake") @(
  "-DBUILD_SHARED_LIBS=OFF","-DLZ4_BUILD_CLI=OFF","-DLZ4_BUILD_LEGACY_LZ4C=OFF","-DLZ4_BUILD_TESTS=OFF")

Log "== pcre2 10.46 (JIT OFF this slice) =="
Build-CMakeDep "pcre2" (Join-Path $Src "pcre2-10.46") @(
  "-DBUILD_SHARED_LIBS=OFF",
  "-DPCRE2_BUILD_PCRE2_8=ON","-DPCRE2_BUILD_PCRE2_16=OFF","-DPCRE2_BUILD_PCRE2_32=OFF",
  "-DPCRE2_BUILD_PCRE2GREP=OFF","-DPCRE2_BUILD_TESTS=OFF","-DPCRE2_SUPPORT_JIT=OFF")
Copy-Item (Join-Path $Sysroot "lib\pcre2-8-static.lib") (Join-Path $Sysroot "lib\pcre2-8.lib") -Force -ErrorAction SilentlyContinue

Log "== libffi 3.5.2 (ports-arm64) =="
Build-CMakeDep "libffi" (Join-Path $T2Root "ports-arm64\libffi") @(
  "-DSRC_DIR=$((Join-Path $Src 'libffi-3.5.2') -replace '\\','/')")

Log "== pixman 0.34.0 (ports-arm64, generic C) =="
Build-CMakeDep "pixman" (Join-Path $T2Root "ports-arm64\pixman") @(
  "-DSRC_DIR=$((Join-Path $Src 'pixman-0.34.0') -replace '\\','/')")

Log "== libxml2 2.9.2 (ports/) =="
Build-CMakeDep "libxml2" (Join-Path $T2Root "ports\libxml2") @(
  "-DSRC_DIR=$((Join-Path $Src 'libxml2-2.9.2') -replace '\\','/')")

} # end CMake deps

if (-not $SkipGlib) {
  Log "== glib 2.88.0 (meson cross aarch64) =="
  $Python  = "C:\ProgramData\miniconda3\python.exe"
  $PkgConf = Join-Path $T2Root "tools\pkgconf\PFiles64\pkgconf-3.0.11\pkg-config.exe"
  $env:PKG_CONFIG = $PkgConf
  $env:PKG_CONFIG_PATH = Join-Path $Sysroot "lib\pkgconfig"
  $env:PATH = "F:\WorkBuddy\WSArebuild\llvm-msvc\clang+llvm-23.1.6-x86_64-pc-windows-msvc\bin;$env:PATH"
  $b = Join-Path $Build "glib"
  if (-not $KeepBuild) { Remove-Item -LiteralPath $b -Recurse -Force -ErrorAction SilentlyContinue }
  $mesonOpts = @(
    "setup","--wipe",$b,(Join-Path $Src "glib-2.88.0"),
    "--cross-file",(Join-Path $T2Root "cross-aarch64-windows-msvc.txt"),
    "--prefix=$SysFwd","--libdir=lib","--buildtype=release","--backend=ninja",
    "-Ddefault_library=static",
    "-Dtests=false","-Dintrospection=disabled","-Ddocumentation=false","-Dman-pages=disabled",
    "-Dglib_debug=disabled","-Dnls=disabled","-Dlibmount=disabled","-Dselinux=disabled",
    "-Dxattr=false","-Dlibelf=disabled","-Ddtrace=disabled","-Dsystemtap=disabled","-Dsysprof=disabled",
    "-Dbsymbolic_functions=false","-Db_vscrt=mt"
  )
  RunLogged "glib setup"   (@($Python,"-m","mesonbuild.mesonmain") + $mesonOpts) (Join-Path $Logs "glib-setup.log") | Out-Null
  RunLogged "glib compile" @($Python,"-m","mesonbuild.mesonmain","compile","-C",$b,"-j","8") (Join-Path $Logs "glib-build.log") | Out-Null
  RunLogged "glib install" @($Python,"-m","mesonbuild.mesonmain","install","-C",$b,"--no-rebuild") (Join-Path $Logs "glib-install.log") | Out-Null
  Get-ChildItem (Join-Path $Sysroot "lib\*.a") -ErrorAction SilentlyContinue | ForEach-Object {
    $n = $_.BaseName -replace '^lib',''
    Copy-Item $_.FullName (Join-Path $Sysroot "lib\$n.lib") -Force
  }
  Log "glib OK"
}

Log "== .pc files =="
function Write-Pc([string]$Name, [string]$Body) {
  Set-Content -LiteralPath (Join-Path $Sysroot "lib\pkgconfig\$Name") -Value $Body -Encoding ascii
}
$pcHead = "prefix=$SysFwd`nlibdir=`${prefix}/lib`nincludedir=`${prefix}/include`n"
Write-Pc "zlib.pc"      ($pcHead + "`nName: zlib`nDescription: zlib compression library`nVersion: 1.3.1`nLibs: -L`${libdir} -lzlib`nCflags: -I`${includedir}`n")
Write-Pc "libffi.pc"    ($pcHead + "`nName: libffi`nDescription: Library supporting Foreign Function Interfaces`nVersion: 3.5.2`nLibs: -L`${libdir} -lffi`nCflags: -I`${includedir} -DFFI_STATIC_BUILD`n")
Write-Pc "pixman-1.pc"  ($pcHead + "`nName: Pixman`nDescription: The pixman library (fast pixel operations)`nVersion: 0.34.0`nLibs: -L`${libdir} -lpixman-1`nCflags: -I`${includedir}/pixman-1`n")
Write-Pc "libpng.pc"    ($pcHead + "`nName: libpng`nDescription: Loads and saves PNG files`nVersion: 1.6.44`nLibs: -L`${libdir} -llibpng16`nCflags: -I`${includedir}/libpng16`n")
Write-Pc "libxml-2.0.pc" ($pcHead + "`nName: libXML`nDescription: libXML library version 2`nVersion: 2.9.2`nLibs: -L`${libdir} -llibxml2`nCflags: -I`${includedir}/libxml2`n")
$lz4pc = Join-Path $Sysroot "lib\pkgconfig\liblz4.pc"
if ((Test-Path $lz4pc) -and -not (Test-Path (Join-Path $Sysroot "lib\pkgconfig\lz4.pc"))) {
  Copy-Item $lz4pc (Join-Path $Sysroot "lib\pkgconfig\lz4.pc") -Force
}

Log "== sysroot-arm64 lib list =="
Get-ChildItem (Join-Path $Sysroot "lib\*.lib") | Sort-Object Name | ForEach-Object {
  Log ("  {0,-26} {1,10:N0}" -f $_.Name, $_.Length)
}
Log "done. sysroot-arm64 = $Sysroot"
