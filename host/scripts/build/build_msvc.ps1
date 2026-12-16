<#
 T1: clang-cl (x86_64-pc-windows-msvc) build of the ported QEMU 11.
 Reproducible driver. All artifacts stay under work\T1.

 Usage (from any cwd):
   powershell -ExecutionPolicy Bypass -File build_msvc.ps1
   powershell -ExecutionPolicy Bypass -File build_msvc.ps1 -Fresh   # re-copy source tree
   powershell -ExecutionPolicy Bypass -File build_msvc.ps1 -Arch arm64  # needs arm64 VS+LLVM

 Known state (see REPORT.md): configure + meson setup succeed after the local patches,
 then meson stops at the missing third-party dependency glib-2.0 (owned by T2).
 #>
param(
    [string]$Arch  = 'x64',
    [switch]$Fresh,
    [switch]$SkipConfigure,
    [switch]$SkipNinja,
    [switch]$KeepProbeHeaders
)

$ErrorActionPreference = 'Stop'

$OpenSourceRoot = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $PSScriptRoot))
$WorkParent = if ($env:WSAREBUILD_WORK) { $env:WSAREBUILD_WORK } else { Join-Path (Get-Location) 'work' }
$Root      = if ($env:T1_ROOT) { $env:T1_ROOT } else { Join-Path $WorkParent 'T1' }
$Src       = Join-Path $Root 'qemu-src-msvc'
$Upstream  = if ($env:QEMU_SOURCE_DIR) { $env:QEMU_SOURCE_DIR } else { Join-Path $OpenSourceRoot 'host\qemu' }
$LogDir    = Join-Path $Root 'logs'
$PythonExe = if ($env:PYTHON_EXE) { $env:PYTHON_EXE } else { (Get-Command python.exe -ErrorAction SilentlyContinue).Source }
if (-not $PythonExe) { $PythonExe = 'python.exe' }
$Bash      = if ($env:GIT_BASH) { $env:GIT_BASH } else { 'C:\Program Files\Git\bin\bash.exe' }
$GitUsrBin = if ($env:GIT_USR_BIN) { $env:GIT_USR_BIN } else { 'C:\Program Files\Git\usr\bin' }
$PyScripts = if ($env:PY_SCRIPTS) { $env:PY_SCRIPTS } else { Join-Path $env:APPDATA 'Python\Python313\Scripts' }
$LlvmBase  = if ($env:LLVM_HOME) { $env:LLVM_HOME } else { 'C:\Program Files\LLVM' }
$VSBase    = if ($env:VS_VCVARS_DIR) { $env:VS_VCVARS_DIR } else { 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build' }

New-Item -ItemType Directory -Force -Path $LogDir | Out-Null

# Native tools may write harmless text to stderr (e.g. WindowsApps python alias);
# do not let PowerShell turn that into a terminating error.
function Invoke-NativeLogged {
    param([string]$Exe, [string[]]$Arguments, [string]$LogFile)
    $old = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & $Exe @Arguments 2>&1 | Tee-Object -FilePath $LogFile | Out-Null
        $code = $LASTEXITCODE
        return $code
    } finally { $ErrorActionPreference = $old }
}

# --- toolchain selection (x64 / arm64) -------------------------------------
if ($Arch -eq 'x64') {
    $LlvmBin = if ($env:LLVM_BIN) { $env:LLVM_BIN } else { Join-Path $LlvmBase 'bin' }
    $Vcvars  = Join-Path $VSBase 'vcvars64.bat'
    $CC      = 'clang-cl.exe'
} elseif ($Arch -eq 'arm64') {
    $LlvmBin = if ($env:LLVM_BIN) { $env:LLVM_BIN } else { Join-Path $LlvmBase 'bin' }
    if (-not (Test-Path -LiteralPath $LlvmBin)) {
        # x86_64 clang-cl cross-compiles with --target=aarch64-pc-windows-msvc
        # (proven P1 + slirp cross build); the aarch64 LLVM binaries would not
        # even run on this x64 host. Only its builtins lib would be missing,
        # and the cross link test showed QEMU does not need it explicitly.
        $LlvmBin = if ($env:LLVM_BIN) { $env:LLVM_BIN } else { Join-Path $LlvmBase 'bin' }
        Write-Host 'T1: arm64 LLVM not installed; using x64 clang-cl --target=aarch64 cross' -ForegroundColor Yellow
    }
    $Vcvars  = Join-Path $VSBase 'vcvarsx86_arm64.bat'
    $CC      = 'clang-cl.exe'
} else {
    throw "Unsupported -Arch '$Arch' (use x64 or arm64)."
}
if (-not (Test-Path -LiteralPath $LlvmBin)) { throw "LLVM bin not found: $LlvmBin (arm64 LLVM not installed yet)" }
if (-not (Test-Path -LiteralPath $Vcvars))  { throw "vcvars not found: $Vcvars" }
$ClangCl = Join-Path $LlvmBin 'clang-cl.exe'
Write-Host "T1: Arch=$Arch CC=$ClangCl" -ForegroundColor Cyan

# --- import vcvars environment into this PowerShell process -----------------
$setOut = & cmd.exe /c "call `"$Vcvars`" >nul 2>&1 && set" 2>&1
foreach ($line in $setOut) {
    if ($line -match '^([^=]+)=(.*)$') {
        $name = $matches[1]; $value = $matches[2]
        if ($name -notin @('ERRORLEVEL','PROMPT')) {
            [Environment]::SetEnvironmentVariable($name, $value, 'Process')
        }
    }
}
# --- fallback：vcvars64.bat 内部要调 reg.exe 查 VS/SDK 路径，若该程序被安全策略拦截，
#     INCLUDE/LIB 会缺 Windows SDK，编译报 'winsock2.h' file not found。这里按盘上实际版本补齐。
if ($env:INCLUDE -notlike '*Windows Kits*') {
    $sdkRoot = 'C:\Program Files (x86)\Windows Kits\10'
    $sdkVer  = Get-ChildItem (Join-Path $sdkRoot 'Include') -Directory -ErrorAction SilentlyContinue |
               Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name
    $msvcRoot = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC'
    $msvcVer  = Get-ChildItem $msvcRoot -Directory -ErrorAction SilentlyContinue |
                Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name
    if ($sdkVer -and $msvcVer) {
        $msvcInc = Join-Path $msvcRoot "$msvcVer\include"
        $msvcLib = Join-Path $msvcRoot "$msvcVer\lib\x64"
        $msvcBin = Join-Path $msvcRoot "$msvcVer\bin\Hostx64\x64"
        $sdkInc  = Join-Path $sdkRoot "Include\$sdkVer"
        $sdkLib  = Join-Path $sdkRoot "Lib\$sdkVer"
        $env:INCLUDE = "$msvcInc;$sdkInc\ucrt;$sdkInc\um;$sdkInc\shared;$sdkInc\winrt;$env:INCLUDE"
        $env:LIB     = "$msvcLib;$sdkLib\ucrt\x64;$sdkLib\um\x64;$env:LIB"
        $env:PATH    = "$msvcBin;$sdkRoot\bin\$sdkVer\x64;$env:PATH"
        Write-Host "T1: SDK env restored manually (sdk=$sdkVer msvc=$msvcVer)" -ForegroundColor Yellow
    } else {
        Write-Warning 'T1: cannot locate SDK/MSVC on disk; build will likely fail on winsock2.h'
    }
}
$env:PATH = "$LlvmBin;$GitUsrBin;$PyScripts;$env:PATH"
$env:CC   = $CC
$env:CXX  = $CC

# --- Phase 3: point meson/pkg-config at the T2 sysroot (MSVC ABI deps) -------
$T2Root = if ($env:T2_ROOT) { $env:T2_ROOT } else { Join-Path $WorkParent 'T2' }
$T2Sysroot = Join-Path $T2Root ($(if ($Arch -eq 'arm64') { 'sysroot-arm64' } else { 'sysroot' }))
$PkgConf   = Join-Path $T2Root 'tools\pkgconf\PFiles64\pkgconf-3.0.11\pkg-config.exe'
if (Test-Path -LiteralPath $T2Sysroot) {
    $env:PKG_CONFIG_PATH = (Join-Path $T2Sysroot 'lib\pkgconfig')
    if (Test-Path -LiteralPath $PkgConf) { $env:PKG_CONFIG = $PkgConf }
    Write-Host "T1: PKG_CONFIG_PATH=$env:PKG_CONFIG_PATH" -ForegroundColor Cyan
} else {
    Write-Warning 'T1: T2 sysroot not found; meson will stop at glib-2.0 (expected until T2 delivered).'
}

# --- Phase 3: force-include the clang-cl shim (POSIX decls + GCC keywords) ----
$ShimSrc = if ($env:MSVC_SHIM_DIR) { $env:MSVC_SHIM_DIR } else { Join-Path $OpenSourceRoot 'host\scripts\build\msvc-shim' }
$ShimFwd = ($ShimSrc -replace '\\','/')
$DstFwd  = ($Src -replace '\\','/')
if ($Arch -eq 'arm64') {
    # M1 minimal arm64: NO env CFLAGS/LDFLAGS here -- env flags would also hit
    # the native (build-machine) compiler and break its sanity check.
    # --target + shim include live in cross-qemu-aarch64-windows-msvc.txt
    # ([binaries] + [built-in options]); no gfxstream/aemu/x64 libs (M3).
    Remove-Item Env:CFLAGS -ErrorAction SilentlyContinue
    Remove-Item Env:CXXFLAGS -ErrorAction SilentlyContinue
    Remove-Item Env:LDFLAGS -ErrorAction SilentlyContinue
    Write-Host 'T1: arm64 minimal (cross file carries target+shim; env flags cleared)' -ForegroundColor Cyan
} elseif (Test-Path -LiteralPath $ShimFwd) {
    # 官方同版本 gfxstream 源码树（头与 official d047a572 逐字节一致，已静态编译）
    $GS      = if ($env:GFXSTREAM_SOURCE_DIR) { ($env:GFXSTREAM_SOURCE_DIR -replace '\\','/') } else { ((Join-Path $OpenSourceRoot 'host\gfxstream') -replace '\\','/') }
    $AemuSrc = Join-Path $OpenSourceRoot 'third_party\aemu'
    $AbslInc = if ($env:ABSEIL_INCLUDE) { $env:ABSEIL_INCLUDE } else { Join-Path $OpenSourceRoot 'third_party\abseil' }
    $GSB     = if ($env:GFXSTREAM_BUILD_DIR) { $env:GFXSTREAM_BUILD_DIR } else { Join-Path $WorkParent 'gfxstream-build-clangcl' }
    $inc = @(
        "-I$ShimFwd",
        "-I$GS/host",
        "-I$GS/host/include",
        "-I$GS/host/features/include",
        "-I$GS/host/common/include",
        "-I$GS/common/base/include",
        "-I$GS/common/logging/include",
        "-I$GS/common/utils/include",
        "-I$GS/common/etc/include",
        "-I$GS/host/gl/OpenGLESDispatch/include",
        "-I$GS/host/gl/glestranslator/common/include",
        # aemu 预编译库（T3-lite/aemu36）的头必须排在仓库 include 之前：
        # 仓库 include/host-common/vm_operations.h 与 aemu36 的字段顺序不同，
        # 混用会让 sVmOps->physicalMemoryGetAddr 偏移错位（已实测跳 0 崩溃）。
        ("-I" + (Join-Path $AemuSrc 'base\include')),
        ("-I" + (Join-Path $AemuSrc 'host-common\include')),
        ("-I" + $AbslInc),
        "-I$DstFwd/include",
        '-DNOMINMAX'
    ) -join ' '
    $env:CFLAGS   = $inc
    $env:CXXFLAGS = $inc
    # Link inputs: clang-cl builtins + T3-lite aemu pipe layer + official emulator DLL import libs.
    # Official DLLs supply the renderer/gfxstream/abseil/emugl/android-emu symbols (T4 side);
    # T3-lite supplies the aemu host-common pipe layer that official qemu also links statically.
    $T3       = if ($env:T3_BUILD) { $env:T3_BUILD } else { Join-Path $WorkParent 'T3-lite\build' }
    $ImpLibs  = if ($env:IMPORT_LIBS) { $env:IMPORT_LIBS } else { Join-Path $WorkParent 'SPIKE-A\import-libs' }
    $DllDir   = if ($env:EMULATOR_LIB64) { $env:EMULATOR_LIB64 } else { Join-Path $WorkParent 'emulator\lib64' }
    $ldparts  = @(
        ('/LIBPATH:' + (Join-Path (Split-Path -Parent $LlvmBin) 'lib\clang\23\lib\windows')),
        'clang_rt.builtins-x86_64.lib',
        # P0 P2: 官方同版本 gfxstream 静态后端（替代官方 DLL，消除头/二进制错位）
        "/LIBPATH:$GSB\host", 'gfxstream_backend_static.lib',
        "/LIBPATH:$GSB\host\common", 'gfxstream_host_common.lib',
        "/LIBPATH:$GSB\host\address_space", 'gfxstream_host_address_space.lib',
        "/LIBPATH:$GSB\host\features", 'gfxstream_features.lib',
        "/LIBPATH:$GSB\host\gl", 'gfxstream-gl-server.lib',
        "/LIBPATH:$GSB\host\gl\OpenGLESDispatch", 'gfxstream_openglesdispatch.lib',
        "/LIBPATH:$GSB\host\gl\glestranslator\common", 'GLcommon.lib',
        "/LIBPATH:$GSB\host\gl\glestranslator\egl", 'EGL_translator_static.lib',
        "/LIBPATH:$GSB\host\gl\glestranslator\gles_v2", 'GLES_V2_translator_static.lib',
        "/LIBPATH:$GSB\host\gl\glestranslator\gles_cm", 'GLES_CM_translator_static.lib',
        "/LIBPATH:$GSB\host\gl\gles1_dec", 'gles1_dec.lib',
        "/LIBPATH:$GSB\host\gl\gles2_dec", 'gles2_dec.lib',
        "/LIBPATH:$GSB\host\gl\glsnapshot", 'GLSnapshot.lib',
        "/LIBPATH:$GSB\host\decoder_common", 'gfxstream_host_decoder_common.lib',
        "/LIBPATH:$GSB\host\compressed_textures", 'gfxstream_host_compressed_textures.lib',
        "/LIBPATH:$GSB\host\library", 'gfxstream_host_library.lib',
        "/LIBPATH:$GSB\host\tracing", 'gfxstream_host_tracing.lib',
        "/LIBPATH:$GSB\host\renderControl_dec", 'renderControl_dec.lib',
        "/LIBPATH:$GSB\common\base", 'gfxstream_common_base.lib',
        "/LIBPATH:$GSB\common\base\windows", 'gfxstream_common_base_windows_compat.lib',
        "/LIBPATH:$GSB\common\logging", 'gfxstream_common_logging.lib',
        "/LIBPATH:$GSB\common\utils", 'gfxstream_common_utils.lib',
        "/LIBPATH:$GSB\common\etc", 'gfxstream_etc.lib',
        "/LIBPATH:$GSB\common\build_info", 'gfxstream_common_build_info.lib',
        "/LIBPATH:$T3\host-common", 'aemu-host-common.lib',
        "/LIBPATH:$T3\base",         'aemu-base.lib',
        "/LIBPATH:$T3\host-common", 'logging-base.lib',
        "/LIBPATH:$T3\windows",      'msvc-posix-compat.lib',
        "/LIBPATH:$ImpLibs", 'libandroid-emu-shared.lib',
        'libandroid-emu-agents.lib',
        'libemugl_common.lib', 'libgfxstream_backend.lib', 'libandroid-emu-base-logging.lib', 'libabseil_dll.lib',
        'libandroid-emu-metrics.lib', 'libandroid-emu-protos.lib',
        'libandroid-emu-tracing.lib', 'libandroid-emu-curl.lib', 'liblibprotobuf.lib',
        'msvcprt.lib', 'msvcrt.lib', 'vcruntime.lib', 'ucrt.lib'
    )
    $env:LDFLAGS  = $ldparts -join ' '
    Write-Host "T1: CFLAGS/CXXFLAGS shim+glue includes injected" -ForegroundColor Cyan
}

# --- (optional) fresh read-only copy of the ported source -------------------
if ($Fresh) {
    if (Test-Path -LiteralPath $Src) { Remove-Item -LiteralPath $Src -Recurse -Force }
    robocopy $Upstream $Src /E /NFL /NDL /NJH /NJS /NP /R:1 /W:1 | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "robocopy failed with $LASTEXITCODE" }
    # mingw build dir must never leak into the MSVC tree
    Remove-Item -LiteralPath (Join-Path $Src 'build') -Recurse -Force -ErrorAction SilentlyContinue
    # carry over an optional QEMU qdev.h patch if the caller provides one
    $wslQdev = $env:WSL_QDEV_H
    if ($wslQdev -and (Test-Path -LiteralPath $wslQdev)) {
        Copy-Item -LiteralPath $wslQdev -Destination (Join-Path $Src 'include\hw\core\qdev.h') -Force
    }
    Write-Host 'T1: source re-copied' -ForegroundColor Green
}
if (-not (Test-Path -LiteralPath (Join-Path $Src 'meson.build'))) { throw "No source at $Src (use -Fresh)" }

# --- apply local meson patches (idempotent) ---------------------------------
$mesonPath = Join-Path $Src 'meson.build'
$meson = Get-Content -LiteralPath $mesonPath -Raw
$orig  = $meson
$meson = $meson.Replace(
    "  elif compiler.get_id() == 'clang' and compiler.compiles('''",
    "  elif compiler.get_id() in ['clang', 'clang-cl'] and compiler.compiles('''")
$meson = $meson.Replace(
    "  if compiler.get_id() == 'clang' and compiler.get_linker_id() != 'ld.lld'",
    "  if compiler.get_id() in ['clang', 'clang-cl'] and \`n     compiler.get_linker_id() not in ['ld.lld', 'lld-link']")
if ($meson -ne $orig) {
    Set-Content -LiteralPath $mesonPath -Value $meson -NoNewline
    Write-Host 'T1: meson.build patched (clang-cl id / lld-link linker)' -ForegroundColor Green
} else {
    Write-Host 'T1: meson.build patches already present' -ForegroundColor DarkGray
}

# --- configure: generate config-host.mak + config-meson.cross ---------------
# arm64 gets its own build dir so the working x64 build is never clobbered.
$BuildDirName = if ($Arch -eq 'arm64') { 'build-arm64' } else { 'build' }
$TargetList   = if ($Arch -eq 'arm64') { 'aarch64-softmmu' } else { 'x86_64-softmmu' }
$ExeName      = if ($Arch -eq 'arm64') { 'qemu-system-aarch64.exe' } else { 'qemu-system-x86_64.exe' }
$buildDir = Join-Path $Src $BuildDirName
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null
if (-not $SkipConfigure) {
    Write-Host 'T1: running configure --skip-meson ...' -ForegroundColor Cyan
    $cfgArgs = @('--cc=clang-cl', '--cxx=clang-cl', '--disable-rust',
                 '--disable-docs', '--enable-slirp', "--target-list=$TargetList",
                 '--disable-tools', '--disable-guest-agent',
                 ('--python=' + ($PythonExe -replace '\\','/')),
                 '--enable-trace-backends=nop',
                 '--skip-meson')
    if ($Arch -eq 'arm64') {
        $cfgArgs += @('--extra-cflags=--target=aarch64-pc-windows-msvc',
                      '--extra-cxxflags=--target=aarch64-pc-windows-msvc')
    }
    $pyDir = (Split-Path -Parent $PythonExe) -replace '\\','/'
    if ($pyDir -match '^([A-Za-z]):/(.*)$') { $pyDir = '/' + $matches[1].ToLower() + '/' + $matches[2] }
    $cfgCmd  = "PATH='$pyDir':`$PATH ../configure " + ($cfgArgs -join ' ')
    Push-Location $buildDir
    try {
        $code = Invoke-NativeLogged -Exe $Bash -Arguments @('-c', $cfgCmd) -LogFile (Join-Path $LogDir 'configure.log')
        if ($code -ne 0) { throw "configure failed ($code)" }
    } finally { Pop-Location }
}

# --- meson setup -------------------------------------------------------------
Write-Host 'T1: running meson setup ...' -ForegroundColor Cyan
Push-Location $Src
try {
    $mesonArgs = @('-m', 'mesonbuild.mesonmain', 'setup')
    if (Test-Path (Join-Path $buildDir 'meson-info\meson-info.json')) { $mesonArgs += '--reconfigure' }
    $mesonArgs += @($BuildDirName,
                   '-Dwerror=false', '-Drust=disabled', '-Dcpp_std=c++23',
                   '-Dbuildtype=release', '-Db_vscrt=md', '-Dtests=disabled', '-Dslirp=enabled')
    if ($Arch -eq 'arm64') {
        # Cross file required: without it meson runs the arm64 sanity-check
        # exe on this x64 host (WinError 216).
        $T2Fwd = $T2Root -replace '\\','/'
        $mesonArgs += @('--cross-file', "$T2Fwd/cross-qemu-aarch64-windows-msvc.txt",
                        '--native-file', "$T2Fwd/native-x86_64-windows-msvc.txt",
                        '-Dgtk=disabled', '-Dsdl=disabled', '-Ddefault_library=shared')
    }
    $code = Invoke-NativeLogged -Exe $PythonExe -Arguments $mesonArgs -LogFile (Join-Path $LogDir 'meson-setup.log')
    if ($code -ne 0) { Write-Warning "T1: meson setup failed ($code) (expected at T2 deps); see log." }
} finally { Pop-Location }

# --- aemu 头优先级：meson 只在首次 setup 采 CFLAGS，--reconfigure 不再更新，
# 所以这里直接对生成的 build.ninja 做一次幂等重排，保证 aemu36 的 host-common
# 头排在仓库 include 之前（否则 QAndroidVmOperations 字段偏移错位，见 P3.4）。
$ninjaPath = Join-Path $buildDir 'build.ninja'
if (Test-Path -LiteralPath $ninjaPath) {
    $ninjaTxt = Get-Content -LiteralPath $ninjaPath -Raw
    $repoArg  = '"-I' + ($Src -replace '\\','/') + '/include"'
    $aemuBefore = '"-I' + ($AemuSrc -replace '\\','/') + '/base/include" "-I' + ($AemuSrc -replace '\\','/') + '/host-common/include"'
    $before = $repoArg + ' ' + $aemuBefore
    $after  = $aemuBefore + ' ' + $repoArg
    if ($ninjaTxt.Contains($before)) {
        Set-Content -LiteralPath $ninjaPath -Value $ninjaTxt.Replace($before, $after) -NoNewline
        Write-Host 'T1: build.ninja include order patched (aemu36 first)' -ForegroundColor Green
    }
}

# --- Phase 3: qapigen output differs between Python 3.13 (Windows conda) and
# 3.14 (WSL mingw build) -> SocketAddressList dropped from sockets module.
# Copy the known-good generated qapi sources from the mingw build, then touch
# them so ninja does not regenerate the broken variant.
$mingwQapi = if ($env:MINGW_QAPI_DIR) { $env:MINGW_QAPI_DIR } else { Join-Path $Root 'mingw-qapi' }
$msvcQapi  = Join-Path $buildDir 'qapi'
if (Test-Path -LiteralPath $mingwQapi) {
    # Fresh builddirs have no qapi/ until ninja generates into it; cp would
    # fail (or partially land) without the directory existing first.
    New-Item -ItemType Directory -Force -Path $msvcQapi | Out-Null
    $srcF = $mingwQapi -replace '\\','/'
    $dstF = $msvcQapi -replace '\\','/'
    & $Bash -c "cp -f '$srcF'/qapi-*.h '$dstF'/ && cp -f '$srcF'/qapi-*.c '$dstF'/ && touch '$dstF'/qapi-*"
    # Empty VERSION in build dir shadows the source VERSION file for abseil <VERSION>
    New-Item -ItemType File -Force -Path (Join-Path $buildDir 'VERSION') | Out-Null
    Write-Host 'T1: copied+touched known-good qapi sources from mingw build' -ForegroundColor Green
}

# --- ninja -------------------------------------------------------------------
if (-not $SkipNinja -and (Test-Path -LiteralPath (Join-Path $buildDir 'build.ninja'))) {
    Write-Host "T1: running ninja ($ExeName target) ..." -ForegroundColor Cyan
    # Build only the qemu exe to skip the optional tools (qemu-io/nbd/img/ga)
    # 但必须同时构建 subprojects/slirp/slirp-0.dll：virtio-wifi 走的是这份 libslirp，
    # exe 并不把 dll 当输入项，只建 exe 的话改了 slirp 源码也不会重链（历史坑）。
    # arm64: slirp comes out as static libslirp.a in this fresh builddir, so
    # there is no dll target to add (dll sync below is then a no-op).
    $ninjaTargets = if ($Arch -eq 'arm64') { @($ExeName) } else { @($ExeName, 'subprojects/slirp/slirp-0.dll') }
    Invoke-NativeLogged -Exe $PythonExe -Arguments (@('-m', 'ninja', '-C', $buildDir) + $ninjaTargets) -LogFile (Join-Path $LogDir 'ninja.log') | Out-Null
    # 必须检查 ninja 退出码：以前只看 exe 是否存在，编译失败会打印 BUILT（拿旧 exe 当成功）
    if ($LASTEXITCODE -ne 0) {
        Write-Host "T1: NINJA FAILED (exit=$LASTEXITCODE) — 编译没成功，exe 是旧的！见 logs\ninja.log" -ForegroundColor Red
        Select-String -LiteralPath (Join-Path $LogDir 'ninja.log') -Pattern 'error:|FAILED:' |
            Select-Object -Last 6 | ForEach-Object { Write-Host ("  " + $_.Line) -ForegroundColor Red }
        exit 1
    }
    # slirp-0.dll 有两个位置：build\subprojects\slirp\（ninja 真正产出的），build\（exe 运行时按
    # “exe 同目录优先”加载的）。不把新 DLL 拷过去，等于改了 libslirp 却一直跑旧代码。
    $slirpFresh = Join-Path $buildDir 'subprojects\slirp\slirp-0.dll'
    $slirpRoot  = Join-Path $buildDir 'slirp-0.dll'
    if (Test-Path -LiteralPath $slirpFresh) {
        Copy-Item -LiteralPath $slirpFresh -Destination $slirpRoot -Force
        Write-Host 'T1: slirp-0.dll synced to build root' -ForegroundColor Green
    }
    if (Test-Path -LiteralPath (Join-Path $buildDir $ExeName)) {
        Write-Host "T1: $ExeName BUILT" -ForegroundColor Green
    } else {
        Write-Warning "T1: $ExeName not found after ninja; see ninja.log"
    }
}

Write-Host 'T1: done. Deliverables in work\T1 (REPORT.md, patches\, logs\).' -ForegroundColor Green

# 构建完自动重嵌 DPI 清单（mt.exe 会重写资源、清单会丢；丢了窗口客户区就不是 1280x720，
# 表现为"只有左上角一块画面"）。这条以前靠人记，漏过两次，所以挂在这里强制跑。
$setdpi = Join-Path (Split-Path -Parent $PSScriptRoot) 'mainline\setdpi.ps1'
if ($Arch -eq 'x64' -and (Test-Path $setdpi)) { & $setdpi -Exe (Join-Path $buildDir $ExeName) }
