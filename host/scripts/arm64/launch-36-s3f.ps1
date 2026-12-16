# API36 ARM64 mainline launch (pool=4: disp0 shielded + external guest 2/3/4).
# Env mirror of x64 mainline launch-36-s3f.ps1, minus -Bluetooth/fhci (WoA
# has no python; no BT device attached, guest bluetooth_on=0 in userdata).
$env:P0_EGL2EGL = '0'
$env:P0_GLES = 'native'
$env:P0_SYNC_INC = '1'
$env:P0_SERIAL_SOCKET = '1'
$env:P0_VSYNC_HZ = '120'
$env:P0_VCPU_BIGBIND = '1'
$env:P0_MAX_OUTPUTS = '4'
$env:P0_EXTRA_APPEND = 'androidboot.qemu.external.displays=0,1280,720,160,0,1,1280,720,160,0,2,1280,720,160,0'
if (-not $env:P0_MULTI_PAINT) { $env:P0_MULTI_PAINT = '1' }  # preset 0 = diag isolation (desktop wedge suspect)
$env:P0_MULTI_INPUT = '1'
$env:P0_HOSTIME = '1'
$env:P0_POOL_HIDE_AT_BOOT = '1'
$env:P0_ADB_VSOCK_PROXY = '1'
Remove-Item Env:ANDROID_EGL_ON_EGL -ErrorAction SilentlyContinue
Remove-Item Env:P0_INPUT_DEV -ErrorAction SilentlyContinue
Remove-Item Env:P0_GFX_DLL -ErrorAction SilentlyContinue
Remove-Item Env:P0_SMP_CORES -ErrorAction SilentlyContinue
$here = $PSScriptRoot
if (-not $here) { $here = Split-Path -Parent $MyInvocation.MyCommand.Path }
& (Join-Path $here 'run-p0-lc2-36-arm64.ps1') -Gpu gfxstream -WaitSec 0
