# x64 mainline launcher (relocatable; keep this file pure ASCII: p0mgr spawns it
# through Windows PowerShell 5.1, which misreads non-ASCII UTF-8 without BOM).
$root = Split-Path -Parent $PSScriptRoot
$env:P0_EGL2EGL = '0'
$env:P0_GLES = 'native'
$env:P0_SYNC_INC = '1'
$env:ANDROID_AVD_HOME = (Join-Path $root 'avd')
$env:P0_SERIAL_SOCKET = '1'
$env:P0_PRESENT_LOG = '1'
$env:P0_HOSTFWD_BASE = '15555'
$env:P0_GUEST_IP = '10.0.2.16'
$env:P0_GFX_HOST_LOG = ((Join-Path $root 'log\p0-gfx-host.txt') -replace '\\','/')
$env:P0_MAX_OUTPUTS = '4'
$env:P0_EXTRA_APPEND = 'androidboot.qemu.external.displays=0,1280,720,160,0,1,1280,720,160,0,2,1280,720,160,0'
$env:P0_VSYNC_HZ = '120'
$env:P0_MULTI_PAINT = '1'
$env:P0_MULTI_INPUT = '1'
$env:P0_TOUCH_TIMING = '1'
$env:P0_HOSTIME = '1'
$env:P0_POOL_HIDE_AT_BOOT = '1'
Remove-Item Env:ANDROID_EGL_ON_EGL -ErrorAction SilentlyContinue
Remove-Item Env:P0_INPUT_DEV -ErrorAction SilentlyContinue
Remove-Item Env:P0_GFX_DLL -ErrorAction SilentlyContinue
Remove-Item Env:P0_SMP_CORES -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path (Join-Path $root 'log') | Out-Null
$runScript = Join-Path $PSScriptRoot 'run-p0-lc2-36-s3f.ps1'
$pwsh = Get-Command pwsh.exe -ErrorAction SilentlyContinue
if ($pwsh) {
  & $pwsh.Source -NoProfile -File $runScript -Gpu gfxstream -Bluetooth -WaitSec 0
} else {
  & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $runScript -Gpu gfxstream -Bluetooth -WaitSec 0
}