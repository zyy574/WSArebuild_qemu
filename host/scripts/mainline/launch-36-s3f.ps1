# API36 task 2: 4 outputs = disp0 (main, shielded/unused) + 3 external 1280x720 (guest 2/3/4).
# P0_MULTI_INPUT=1 adds virtio-multitouch-pci serial=local:1..3 (appended last) + local:0 pinned.
$env:P0_EGL2EGL = '0'
$env:P0_GLES = 'native'
$env:P0_SYNC_INC = '1'
$env:ANDROID_AVD_HOME = 'F:\WorkBuddy\WSArebuild\output\p0\avd'
$env:P0_SERIAL_SOCKET = '1'
$env:P0_PRESENT_LOG = '1'
$env:P0_HOSTFWD_BASE = '15555'
$env:P0_GUEST_IP = '10.0.2.16'
$env:P0_GFX_HOST_LOG = 'F:/WorkBuddy/WSArebuild/output/p0/api36/log/p0-gfx-host.txt'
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
# WaitSec 0 = unlimited (timeout auto-exit off, 2026-12-14): wait until QEMU exits or manager stops it.
# NOTE: keep this file pure ASCII - the manager spawns it via Windows PowerShell 5.1,
# which misreads UTF-8-no-BOM and silently aborts on non-ASCII bytes.
& pwsh -NoProfile -File 'F:\WorkBuddy\WSArebuild\output\p0\api36\run-p0-lc2-36-s3f.ps1' -Gpu gfxstream -Bluetooth -WaitSec 0
