# =============================================================================
# build_deps.ps1 — T2：用 MSVC(cl.exe；与 clang-cl 同 MSVC ABI) 从源码编
#                  QEMU/android-emu 所需第三方依赖，产出静态 sysroot
#                  (include + lib + lib\pkgconfig + sysroot.cmake)
#
# 可复跑：默认清空 build\<dep> 后重编。
#
# 用法（任意目录）：
#   pwsh -NoProfile -ExecutionPolicy Bypass -File build_deps.ps1
#   pwsh -NoProfile -ExecutionPolicy Bypass -File build_deps.ps1 -SkipGlib -SkipTest
#   pwsh -NoProfile -ExecutionPolicy Bypass -File build_deps.ps1 -KeepBuild
#
# 前置：VS 2026(18) + Win SDK 26100 + cmake/ninja(VS 自带) + python(conda)
#       meson 装在 python user site；pkgconf 在 tools\pkgconf\...
# =============================================================================
param(
  [string]$T2Root  = "",
  [string]$DepsSrc = "",
  [switch]$SkipGlib,
  [switch]$SkipTest,
  [switch]$KeepBuild
)

$ErrorActionPreference = "Stop"
$ProgressPreference    = "SilentlyContinue"

$OpenSourceRoot = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $PSScriptRoot))
$WorkParent = if ($env:WSAREBUILD_WORK) { $env:WSAREBUILD_WORK } else { Join-Path (Get-Location) "work" }
if (-not $T2Root)  { $T2Root  = if ($env:T2_ROOT) { $env:T2_ROOT } else { Join-Path $WorkParent "T2" } }
if (-not $DepsSrc) { $DepsSrc = if ($env:DEPS_SOURCE_DIR) { $env:DEPS_SOURCE_DIR } else { Join-Path $OpenSourceRoot "third_party\deps" } }

# ---------- 固定路径 ----------------------------------------------------------
$VcVars  = if ($env:VS_VCVARS_BAT) { $env:VS_VCVARS_BAT } else { "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" }
$Python  = if ($env:PYTHON_EXE) { $env:PYTHON_EXE } else { (Get-Command python.exe -ErrorAction SilentlyContinue).Source }
if (-not $Python) { $Python = "python.exe" }
$PkgConf = Join-Path $T2Root "tools\pkgconf\PFiles64\pkgconf-3.0.11\pkg-config.exe"

$Src     = Join-Path $T2Root "src"
$Build   = Join-Path $T2Root "build"
$Logs    = Join-Path $T2Root "logs"
$Sysroot = Join-Path $T2Root "sysroot"
$Ports   = if ($env:T2_PORTS_DIR) { $env:T2_PORTS_DIR } else { Join-Path $OpenSourceRoot "host\scripts\deps\ports" }
$TestDir = if ($env:T2_TEST_DIR) { $env:T2_TEST_DIR } else { Join-Path $OpenSourceRoot "host\scripts\deps\test" }
$SysFwd  = $Sysroot -replace '\\','/'

foreach ($p in @($Src,$Build,$Logs,$Sysroot,(Join-Path $Sysroot "include"),(Join-Path $Sysroot "lib"),(Join-Path $Sysroot "lib\pkgconfig"))) {
  New-Item -ItemType Directory -Force -Path $p | Out-Null
}

function Log([string]$m) { Write-Host "[T2] $m" }

# ---------- MSVC 环境 ---------------------------------------------------------
function Import-VcEnv {
  $dump = cmd /c ('call "{0}" >nul 2>&1 && set' -f $VcVars)
  if ($LASTEXITCODE -ne 0) { throw "vcvars64.bat 调用失败" }
  foreach ($line in $dump) {
    if ($line -match '^[A-Za-z_][A-Za-z0-9_()]*=(.*)$') {
      $n = $line.Substring(0, $line.IndexOf('='))
      $v = $line.Substring($line.IndexOf('=') + 1)
      [Environment]::SetEnvironmentVariable($n, $v, 'Process')
    }
  }
  $env:PYTHONPATH      = Join-Path $env:APPDATA "Python\Python313\site-packages"
  $env:PKG_CONFIG      = $PkgConf
  $env:PKG_CONFIG_PATH = Join-Path $Sysroot "lib\pkgconfig"
  Log "cl    = $((Get-Command cl.exe).Source)"
  Log "cmake = $((Get-Command cmake.exe).Source)"
}

function RunLogged {
  param([string]$Name, [string[]]$Cmd, [string]$LogFile)
  $exe  = $Cmd[0]
  $rest = if ($Cmd.Count -gt 1) { $Cmd[1..($Cmd.Count-1)] } else { @() }
  $out  = & $exe @rest 2>&1 | Tee-Object -FilePath $LogFile
  if ($LASTEXITCODE -ne 0) {
    $out | Select-Object -Last 30 | ForEach-Object { Write-Host "    $_" }
    throw "$Name 失败 (exit=$LASTEXITCODE)，日志: $LogFile"
  }
  return $out
}

$CommonCMakeArgs = @(
  "-G","Ninja",
  "-DCMAKE_BUILD_TYPE=Release",
  "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded",   # /MT 静态 CRT
  "-DCMAKE_POLICY_DEFAULT_CMP0091=NEW",          # 让老 project() 也认 MSVC_RUNTIME_LIBRARY
  "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",          # CMake 4.x 兼容老 project()
  "-DCMAKE_INSTALL_PREFIX=$SysFwd"               # 正斜杠，避免 \W 转义问题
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

# =============================================================================
# 0. 解压源码（deps-src → src；复制出来编，不动 deps-src）
# =============================================================================
$Tarballs = [ordered]@{
  "zlib-1.3.1"    = "zlib-1.3.1.tar.gz"
  "libpng-1.6.44" = "libpng-1.6.44.tar.gz"
  "lz4-1.10.0"    = "lz4-1.10.0.tar.gz"
  "pcre2-10.46"   = "pcre2-10.46.tar.gz"
  "libffi-3.5.2"  = "libffi-3.5.2.tar.gz"
  "pixman-0.34.0" = "pixman-0.34.0.tar.gz"
  "libxml2-2.9.2" = "libxml2-2.9.2.tar.gz"
  "glib-2.88.0"   = "glib-2.88.0.tar.xz"
}
foreach ($k in $Tarballs.Keys) {
  if (-not (Test-Path (Join-Path $Src $k))) {
    Log "解压 $($Tarballs[$k])"
    & tar.exe -xf (Join-Path $DepsSrc $Tarballs[$k]) -C $Src
    if ($LASTEXITCODE -ne 0) { Write-Warning "解压 $k 报错（glib 的 COPYING 是符号链接，可忽略）" }
  }
}

# =============================================================================
# 1. zlib 1.3.1 —— 最小依赖，先打通 cl.exe + CMake 流程
# =============================================================================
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

# =============================================================================
# 2. libpng 1.6.44（依赖 zlib）
# =============================================================================
Log "== libpng 1.6.44 =="
Build-CMakeDep "libpng" (Join-Path $Src "libpng-1.6.44") @(
  "-DPNG_SHARED=OFF","-DPNG_STATIC=ON","-DPNG_TESTS=OFF","-DPNG_TOOLCHAIN_BUILD=OFF",
  "-DZLIB_ROOT=$SysFwd","-DCMAKE_PREFIX_PATH=$SysFwd")
Copy-Item (Join-Path $Sysroot "lib\libpng16_static.lib") (Join-Path $Sysroot "lib\libpng16.lib") -Force

# =============================================================================
# 3. lz4 1.10.0
# =============================================================================
Log "== lz4 1.10.0 =="
Build-CMakeDep "lz4" (Join-Path $Src "lz4-1.10.0\build\cmake") @(
  "-DBUILD_SHARED_LIBS=OFF","-DLZ4_BUILD_CLI=OFF","-DLZ4_BUILD_LEGACY_LZ4C=OFF","-DLZ4_BUILD_TESTS=OFF")

# =============================================================================
# 4. pcre2 10.46（glib 依赖）
# =============================================================================
Log "== pcre2 10.46 =="
Build-CMakeDep "pcre2" (Join-Path $Src "pcre2-10.46") @(
  "-DBUILD_SHARED_LIBS=OFF",
  "-DPCRE2_BUILD_PCRE2_8=ON","-DPCRE2_BUILD_PCRE2_16=OFF","-DPCRE2_BUILD_PCRE2_32=OFF",
  "-DPCRE2_BUILD_PCRE2GREP=OFF","-DPCRE2_BUILD_TESTS=OFF","-DPCRE2_SUPPORT_JIT=ON")
Copy-Item (Join-Path $Sysroot "lib\pcre2-8-static.lib") (Join-Path $Sysroot "lib\pcre2-8.lib") -Force

# =============================================================================
# 5. libffi 3.5.2（glib/gobject 依赖；cl /EP + ml64 汇编 win64_intel.S）
# =============================================================================
Log "== libffi 3.5.2 =="
Build-CMakeDep "libffi" (Join-Path $Ports "libffi") @("-DSRC_DIR=$((Join-Path $Src 'libffi-3.5.2') -replace '\\','/')")

# =============================================================================
# 6. pixman 0.34.0（QEMU 依赖；上游无 meson，用自研 CMake 端口）
# =============================================================================
Log "== pixman 0.34.0 =="
Build-CMakeDep "pixman" (Join-Path $Ports "pixman") @("-DSRC_DIR=$((Join-Path $Src 'pixman-0.34.0') -replace '\\','/')")

# =============================================================================
# 7. libxml2 2.9.2（android-emu 依赖；上游无 CMake，用自研 CMake 端口）
# =============================================================================
Log "== libxml2 2.9.2 =="
Build-CMakeDep "libxml2" (Join-Path $Ports "libxml2") @("-DSRC_DIR=$((Join-Path $Src 'libxml2-2.9.2') -replace '\\','/')")

# =============================================================================
# 8. glib 2.88.0（QEMU 核心；meson + MSVC）
# =============================================================================
if (-not $SkipGlib) {
  Log "== glib 2.88.0 =="
  $b = Join-Path $Build "glib"
  if (-not $KeepBuild) { Remove-Item -LiteralPath $b -Recurse -Force -ErrorAction SilentlyContinue }
  $mesonOpts = @(
    "setup","--wipe",$b,(Join-Path $Src "glib-2.88.0"),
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
  # meson(MSCV) 产出 lib*.a，补 MSVC 链接器认的 .lib 别名
  Get-ChildItem (Join-Path $Sysroot "lib\*.a") -ErrorAction SilentlyContinue | ForEach-Object {
    $n = $_.BaseName -replace '^lib',''
    Copy-Item $_.FullName (Join-Path $Sysroot "lib\$n.lib") -Force
  }
  Log "glib OK"
}

# =============================================================================
# 9. 补 .pc（pkg-config 走 <sysroot>/lib/pkgconfig，pkgconf 会自动按它重定位 prefix）
# =============================================================================
Log "== 生成 .pc =="
function Write-Pc([string]$Name, [string]$Body) {
  $p = Join-Path $Sysroot "lib\pkgconfig\$Name"
  if (-not (Test-Path $p)) { Set-Content -LiteralPath $p -Value $Body -Encoding ascii }
}
$pcHead = "prefix=$SysFwd`nlibdir=`${prefix}/lib`nincludedir=`${prefix}/include`n"

Write-Pc "zlib.pc"      ($pcHead + "`nName: zlib`nDescription: zlib compression library`nVersion: 1.3.1`nLibs: -L`${libdir} -lzlib`nCflags: -I`${includedir}`n")
Write-Pc "libffi.pc"    ($pcHead + "`nName: libffi`nDescription: Library supporting Foreign Function Interfaces`nVersion: 3.5.2`nLibs: -L`${libdir} -lffi`nCflags: -I`${includedir} -DFFI_STATIC_BUILD`n")
Write-Pc "pixman-1.pc"  ($pcHead + "`nName: Pixman`nDescription: The pixman library (fast pixel operations)`nVersion: 0.34.0`nLibs: -L`${libdir} -lpixman-1`nCflags: -I`${includedir}/pixman-1`n")
Write-Pc "libpng.pc"    ($pcHead + "`nName: libpng`nDescription: Loads and saves PNG files`nVersion: 1.6.44`nLibs: -L`${libdir} -llibpng16`nCflags: -I`${includedir}/libpng16`n")
Write-Pc "libxml-2.0.pc" ($pcHead + "`nName: libXML`nDescription: libXML library version 2`nVersion: 2.9.2`nLibs: -L`${libdir} -llibxml2`nCflags: -I`${includedir}`n")
$lz4pc = Join-Path $Sysroot "lib\pkgconfig\liblz4.pc"
if ((Test-Path $lz4pc) -and -not (Test-Path (Join-Path $Sysroot "lib\pkgconfig\lz4.pc"))) {
  Copy-Item $lz4pc (Join-Path $Sysroot "lib\pkgconfig\lz4.pc") -Force
}

# =============================================================================
# 10. 一致性检查：/MT + 产物清单
# =============================================================================
Log "== 校验 /MT =="
$bad = @()
foreach ($d in @("zlib","libpng","lz4","pcre2","libffi","pixman","libxml2")) {
  $nj = Join-Path $Build "$d\build.ninja"
  if (Test-Path $nj) {
    $flags = (Select-String -Path $nj -Pattern "[-/]MTd?\b|[-/]MDd?\b" -AllMatches).Matches.Value | Sort-Object -Unique
    if (($flags -notcontains "-MT") -and ($flags -notcontains "/MT")) { $bad += "$d($($flags -join ','))" }
  }
}
if ($bad.Count -gt 0) { Write-Warning "非 /MT：$($bad -join '；')" } else { Log "全部依赖 = /MT 静态 CRT" }

Log "== sysroot lib 清单 =="
Get-ChildItem (Join-Path $Sysroot "lib\*.lib") | Sort-Object Name | ForEach-Object {
  Log ("  {0,-26} {1,10:N0}" -f $_.Name, $_.Length)
}

# =============================================================================
# 11. 验收：find_package(Sysroot) + 静态链接 + 运行
# =============================================================================
if (-not $SkipTest) {
  Log "== 验收测试 =="
  $tb = Reset-BuildDir "test"
  RunLogged "test configure" @("cmake.exe","-S",$TestDir,"-B",$tb,"-G","Ninja",
    "-DT2_SYSROOT=$SysFwd","-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded") (Join-Path $Logs "test-configure.log") | Out-Null
  RunLogged "test build" @("cmake.exe","--build",$tb) (Join-Path $Logs "test-build.log") | Out-Null
  & (Join-Path $tb "smoke.exe")
  if ($LASTEXITCODE -ne 0) { throw "smoke.exe 运行失败" }

  # 11b. meson + pkg-config 消费链路（模拟 T1 的 QEMU meson）
  Log "== 验收测试 2：meson + pkg-config =="
  $mb = Reset-BuildDir "meson-consumer"
  RunLogged "meson-consumer setup" @($Python,"-m","mesonbuild.mesonmain","setup",$mb,(Join-Path $TestDir "meson-consumer"),
    "--backend=ninja","--buildtype=release","-Db_vscrt=mt") (Join-Path $Logs "meson-consumer-setup.log") | Out-Null
  RunLogged "meson-consumer build" @($Python,"-m","mesonbuild.mesonmain","compile","-C",$mb) (Join-Path $Logs "meson-consumer-build.log") | Out-Null
  & (Join-Path $mb "mconsumer.exe")
  if ($LASTEXITCODE -ne 0) { throw "mconsumer.exe 运行失败" }
}

Log "完成。sysroot = $Sysroot"

