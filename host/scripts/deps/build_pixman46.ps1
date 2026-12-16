<#
 T2b: swap sysroot pixman 0.34.0 -> 0.46.4 (match verified mingw).
 Builds pixman 0.46.4 with cl.exe /MT static via meson, backs up 0.34, replaces in sysroot, reruns smoke.
 All under work\T2. Does not touch mingw tree / shared sources.
#>
param([switch]$SkipSmoke)
$ErrorActionPreference = 'Stop'
$WorkParent = if ($env:WSAREBUILD_WORK) { $env:WSAREBUILD_WORK } else { Join-Path (Get-Location) 'work' }
$T2     = if ($env:T2_ROOT) { $env:T2_ROOT } else { Join-Path $WorkParent 'T2' }
$Src    = if ($env:PIXMAN_SOURCE_DIR) { $env:PIXMAN_SOURCE_DIR } else { Join-Path $T2 'src\pixman-0.46.4' }
$Stage  = Join-Path $T2 'stage-pixman46'
$Sysroot= Join-Path $T2 'sysroot'
$Backup = if ($env:PIXMAN_BACKUP_DIR) { $env:PIXMAN_BACKUP_DIR } else { Join-Path $T2 'backup-pixman-0.34' }
$Vcvars = if ($env:VS_VCVARS_BAT) { $env:VS_VCVARS_BAT } else { 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat' }
$Python = if ($env:PYTHON_EXE) { $env:PYTHON_EXE } else { (Get-Command python.exe -ErrorAction SilentlyContinue).Source }
if (-not $Python) { $Python = 'python.exe' }
$Ninja  = if ($env:NINJA_EXE) { $env:NINJA_EXE } else { 'C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe' }

New-Item -ItemType Directory -Force -Path $Stage | Out-Null
# import vcvars
$setOut = & cmd.exe /c "call `"$Vcvars`" >nul 2>&1 && set" 2>&1
foreach ($line in $setOut) { if ($line -match '^([^=]+)=(.*)$') { [Environment]::SetEnvironmentVariable($matches[1],$matches[2],'Process') } }
$env:PYTHONPATH = (Join-Path $env:APPDATA 'Python\Python313\site-packages')

if (-not (Test-Path (Join-Path $Src 'meson.build'))) {
  $OpenSourceRoot = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $PSScriptRoot))
  $DepsSrc = if ($env:DEPS_SOURCE_DIR) { $env:DEPS_SOURCE_DIR } else { Join-Path $OpenSourceRoot 'third_party\deps' }
  $tarball = Join-Path $DepsSrc 'pixman-0.46.4.tar.gz'
  if (Test-Path $tarball) {
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Src) | Out-Null
    & tar.exe -xf $tarball -C (Split-Path -Parent $Src)
  }
}
if (-not (Test-Path (Join-Path $Src 'meson.build'))) { throw "pixman 0.46.4 src missing: $Src (place pixman-0.46.4.tar.gz in $DepsSrc or set PIXMAN_SOURCE_DIR)" }

# clean stage
if (Test-Path $Stage) { Remove-Item $Stage -Recurse -Force }
New-Item -ItemType Directory -Force -Path $Stage | Out-Null

Write-Host '[T2b] meson setup pixman 0.46.4 (static /MT, MMX off, SSE2/SSSE3 on)' -ForegroundColor Cyan
Push-Location $Src
$setup = @('-m','mesonbuild.mesonmain','setup','build','--backend=ninja',
           '--default-library=static','-Db_vscrt=mt','-Dmmx=disabled','-Dsse2=enabled','-Dssse3=enabled',
           "--prefix=$Stage")
& $Python @setup
if ($LASTEXITCODE -ne 0) { Pop-Location; throw "meson setup failed" }
& $Ninja -C build install
$rc = $LASTEXITCODE
Pop-Location
if ($rc -ne 0) { throw "ninja install failed ($rc)" }

# locate built static lib
$lib = Get-ChildItem $Stage -Recurse -Include 'libpixman-1.a','pixman-1.lib' -File | Select-Object -First 1
if (-not $lib) { throw "pixman static lib not found in stage" }
Write-Host ("[T2b] built lib: " + $lib.FullName) -ForegroundColor Green

# backup 0.34
if (-not (Test-Path $Backup)) {
  New-Item -ItemType Directory -Force -Path $Backup | Out-Null
  Copy-Item (Join-Path $Sysroot 'lib\pixman-1.lib') $Backup -Force -ErrorAction SilentlyContinue
  Copy-Item (Join-Path $Sysroot 'lib\pkgconfig\pixman-1.pc') $Backup -Force -ErrorAction SilentlyContinue
  Copy-Item (Join-Path $Sysroot 'include\pixman-1') (Join-Path $Backup 'include-pixman-1') -Recurse -Force -ErrorAction SilentlyContinue
  Write-Host "[T2b] backed up 0.34 -> $Backup" -ForegroundColor Green
}

# replace lib
Copy-Item $lib.FullName (Join-Path $Sysroot 'lib\pixman-1.lib') -Force
# replace headers
$dstInc = Join-Path $Sysroot 'include\pixman-1'
if (Test-Path $dstInc) { Remove-Item $dstInc -Recurse -Force }
Copy-Item (Join-Path $Stage 'include\pixman-1') $dstInc -Recurse -Force
# replace .pc (fix prefix to sysroot)
$pcSrc = Get-ChildItem $Stage -Recurse -Filter 'pixman-1.pc' -File | Select-Object -First 1
if ($pcSrc) {
  $pc = Get-Content $pcSrc.FullName -Raw
  $pc = $pc -replace [regex]::Escape($Stage), $Sysroot
  Set-Content -Path (Join-Path $Sysroot 'lib\pkgconfig\pixman-1.pc') -Value $pc -NoNewline
}
Write-Host '[T2b] sysroot pixman replaced with 0.46.4' -ForegroundColor Green

# verify version
$ver = Get-ChildItem $Sysroot -Recurse -Filter 'pixman-version.h' -File | Select-Object -First 1
if ($ver) { Select-String -Path $ver.FullName -Pattern 'PIXMAN_VERSION_(MAJOR|MINOR|MICRO)' | Select-Object -ExpandProperty Line }

if (-not $SkipSmoke) {
  Write-Host '[T2b] rerun smoke' -ForegroundColor Cyan
  $testDir = Join-Path $T2 'build\test'
  Push-Location $testDir
  & $Ninja
  if ($LASTEXITCODE -ne 0) { Pop-Location; throw "smoke rebuild failed" }
  & (Join-Path $testDir 'smoke.exe')
  Pop-Location
}
Write-Host '[T2b] done' -ForegroundColor Green