# R158 mainline ARM64 launcher: QEMU 11 (MSVC, aarch64) + API36 arm64 guest.
# Port of mainline output\p0\api36\run-p0-lc2-36-s3f.ps1 to the virt machine:
#   -M virt,gic-version=3, WHPX, -cpu max, PCI pins as proven since R24-R47
#   (gpu01 rng02 wifi03 serial04 system05 vendor06 userdata07 metadata08
#    vsock09 keyboard0a ASG0b multitouch0c + unpinned extras appended LAST).
# Pool=4: P0_MAX_OUTPUTS=4 on the gpu + 3 external displays in append +
# P0_MULTI_INPUT touch devices local:1..3 (unpinned, at command-line end).
# Drives: system/vendor snapshot=on (protected bases); userdata+metadata
# snapshot=off (persistent /data incl. hostime install + settings).
# Scheme 1 sparse userdata: single qcow2 seed (no backing chain) copied to
# run\ud-userdata.qcow2, host grows virtual size to P0_DATA_MAX_GB; guest
# ext4 is grown once after boot by p0mgr (online resize2fs from p0e2fs).
# NO bluetooth device (WoA has no python for fhci; guest side handled by
# settings bluetooth_on=0 persisted in userdata - AGENTS API36 supplement).
# WaitSec: >0 = kill own QEMU after that many seconds (debug only);
#          0 = wait until QEMU exits (manager-driven normal mode).
# Pure ASCII (spawned under Windows PowerShell 5.1 on the ARM machine).
param([int]$WaitSec = 0, [string]$Gpu = 'gfxstream')
$ErrorActionPreference = 'Continue'
$apiDir = $PSScriptRoot
if (-not $apiDir) { $apiDir = Split-Path -Parent $MyInvocation.MyCommand.Path }
$root = Split-Path -Parent $apiDir
$bin  = Join-Path $root 'bin'
$img  = Join-Path $root 'images'
$log  = Join-Path $root 'log'
$run  = Join-Path $root 'run'
foreach ($d in @($log, $run)) { New-Item -ItemType Directory -Force -Path $d | Out-Null }
$rom  = Join-Path $root 'share\qemu'
$exe  = Join-Path $bin 'qemu-system-aarch64.exe'
$qemuImg = Join-Path $bin 'x64tools\qemu-img.exe'
$kernel  = Join-Path $img 'kernel-ranchu-ksu-arm64'
$initrd  = Join-Path $img 'ramdisk-gsi36.img'
$system  = Join-Path $img 'system-gsi.img'
$vendor  = Join-Path $img 'vendor-gsi36.img'
$udSeed = Join-Path $img 'ud-seed.qcow2'
$userdata = Join-Path $run 'ud-userdata.qcow2'
$metadata = Join-Path $img 'metadata-raw.img'
foreach ($need in @($exe, $qemuImg, $kernel, $initrd, $system, $vendor, $udSeed, $metadata)) {
    if (-not (Test-Path -LiteralPath $need)) { Write-Host ("MISSING: " + $need); exit 2 }
}
$dataMaxRaw = if ($env:P0_DATA_MAX_GB) { $env:P0_DATA_MAX_GB } else { '64' }
if ($dataMaxRaw -notmatch '^\d+$' -or [int]$dataMaxRaw -lt 8 -or [int]$dataMaxRaw -gt 512) {
    Write-Host ("BAD P0_DATA_MAX_GB='" + $dataMaxRaw + "' (expected integer 8..512 GiB)")
    exit 2
}
$dataMaxGb = [int]$dataMaxRaw
if (-not (Test-Path -LiteralPath $userdata)) { Copy-Item -LiteralPath $udSeed -Destination $userdata -Force }
function Get-UdVirtualSize([string]$p) {
    $raw = (& $qemuImg info --output=json $p 2>&1 | Out-String)
    if ($LASTEXITCODE -ne 0 -or -not $raw) { throw ("qemu-img info failed: " + $raw) }
    return [uint64](($raw | ConvertFrom-Json).'virtual-size')
}
$udCur = Get-UdVirtualSize $userdata
$udTarget = [uint64]$dataMaxGb * 1GB
if ($udCur -lt $udTarget) {
    & $qemuImg resize -f qcow2 $userdata ("{0}G" -f $dataMaxGb) | Out-Null
    if ($LASTEXITCODE -ne 0) { throw ("qemu-img resize failed: " + $userdata) }
    $udCur = Get-UdVirtualSize $userdata
} elseif ($udCur -gt $udTarget) {
    Write-Warning ("userdata virtual capacity {0:N1} GiB exceeds P0_DATA_MAX_GB={1}; shrink requires reset (delete {2}); keeping current size." -f ($udCur/1GB), $dataMaxGb, $userdata)
}
$udPhys = (Get-Item -LiteralPath $userdata).Length
$dataLine = ("DATA cap_gb={0} virtual_gb={1:N1} physical_mb={2:N1} path={3}" -f $dataMaxGb, ($udCur/1GB), ($udPhys/1MB), $userdata)
Write-Output $dataLine
Set-Content -LiteralPath (Join-Path $log 'data-cap.txt') -Value $dataLine -Encoding UTF8
# env defaults (launch script normally sets these; keep run standalone-safe)
if (-not $env:P0_EGL2EGL) { $env:P0_EGL2EGL = '0' }
if (-not $env:P0_GLES) { $env:P0_GLES = 'native' }
if (-not $env:P0_SYNC_INC) { $env:P0_SYNC_INC = '1' }
if (-not $env:P0_VSYNC_HZ) { $env:P0_VSYNC_HZ = '120' }
if (-not $env:P0_VCPU_BIGBIND) { $env:P0_VCPU_BIGBIND = '1' }
Remove-Item Env:ANDROID_EGL_ON_EGL -ErrorAction SilentlyContinue
$smpCores = if ($env:P0_QEMU_SMP_CORES) { $env:P0_QEMU_SMP_CORES } elseif ($env:P0_SMP_CORES) { $env:P0_SMP_CORES } else { '4' }
$qemuMemMb = if ($env:P0_QEMU_MEM_MB) { $env:P0_QEMU_MEM_MB } else { '4096' }
# ARM GSI guest kernel panics at ~22-31s when booted with -m 3072
# (pagetypeinfo_showfree_print Oops at fffffffe00000000 on system_server
# startup); -m 4096 boots cleanly. Manager's x64 default is 3072, so clamp
# the ARM guest minimum to 4096 regardless of what the manager passes.
if ([int]$qemuMemMb -lt 4096) { $qemuMemMb = '4096' }
# boot_devices ONLY in bootconfig trailer (space-separated). API36 init
# does not split the comma cmdline form and it shadows the bootconfig value,
# which stops /dev/block/platform mirror links being generated (diag boot
# 2026-12-16: metadata+vendor mounts failed ENOENT, InitFatalReboot loop).
$bootDevices = ''
$app  = "console=ttyAMA0 earlycon=pl011,0x9000000 clocksource=pit no_timer_check loop.max_part=7 " +
        "ramoops.mem_address=0xff018000 ramoops.mem_size=0x10000 memmap=0x10000`$0xff018000 printk.devkmsg=on log_buf_len=4194304 " +
        "androidboot.console=ttyAMA0 androidboot.hardware=ranchu androidboot.qemu=1 " +
        "androidboot.qemu.avd_name=p0a androidboot.qemu.skin=1280x720 androidboot.qemu.vsync=120 " +
        "androidboot.hardware.gltransport=pipe androidboot.qemu.gltransport.name=pipe " +
        "androidboot.qemu.gltransport.drawFlushInterval=800 androidboot.opengles.version=196608 " +
        "androidboot.debug.hwui.renderer=skiagl androidboot.debug.sf.nobootanimation=1 " +
        "androidboot.dalvik.vm.heapsize=576m androidboot.logcat=*:I " +
        "androidboot.serialno=EMULATOR37X4X2X0 " +
        "mac80211_hwsim.radios=0 " +
        "androidboot.hardware.vulkan=ranchu androidboot.qemu.virtiowifi=1 androidboot.qemu.settings.system.screen_off_timeout=2147483647 androidboot.qemu.hwcodec.avcdec=2 androidboot.qemu.hwcodec.hevcdec=2 androidboot.qemu.hwcodec.vpxdec=2 androidboot.qemu.camera_hq_edge_processing=0 androidboot.qemu.camera_protocol_ver=1 androidboot.qemu.cpuvulkan.version=4206592 bootconfig "
if ($env:P0_EXTRA_APPEND) { $app = $app + $env:P0_EXTRA_APPEND + ' ' }
$maxOut = ''
if ($Gpu -eq 'gfxstream') {
    if ($env:P0_MAX_OUTPUTS) { $maxOut = ",max_outputs=$($env:P0_MAX_OUTPUTS)" }
    $gpuPart = "-device virtio-gpu-gfxstream-pci,addr=01.0$maxOut "
} else { $gpuPart = '' }
$hvc0 = ((Join-Path $log 'guest-hvc0.txt') -replace '\\', '/')
$hvc1 = ((Join-Path $log 'guest-logcat.txt') -replace '\\', '/')
$gfxlog = $env:P0_GFX_HOST_LOG
if (-not $gfxlog) { $gfxlog = ((Join-Path $log 'p0-gfx-host.txt') -replace '\\', '/'); $env:P0_GFX_HOST_LOG = $gfxlog }
$extraInputPart = ''
if ($env:P0_MULTI_INPUT) {
    $cnt = 3
    if ($env:P0_MAX_OUTPUTS) { $cnt = [Math]::Max(0, [int]$env:P0_MAX_OUTPUTS - 1) }
    for ($i = 1; $i -le $cnt; $i++) { $extraInputPart += "-device virtio-multitouch-pci,serial=local:$i " }
}
# mem-opt: virtio-balloon/free-page-reporting is disabled by default; enable only with P0_BALLOON=1.
$balloonPart = if ($env:P0_BALLOON -eq '1') { "-device virtio-balloon-pci,free-page-reporting=on,deflate-on-oom=on " } else { "" }
$a = "-L `"$rom`" -M virt,gic-version=3 -accel whpx -cpu max -smp cores=$smpCores -m $qemuMemMb " +
     "-display none -monitor none -nic none -qmp tcp:127.0.0.1:14466,server,nowait " +
     $gpuPart +
     "-device virtio-rng-pci,addr=02.0 " +
     "-device virtio-wifi-pci,addr=03.0,disable-legacy=on " +
     "-device virtio-serial-pci,ioeventfd=off,addr=04.0,id=vser0 " +
     "-chardev `"file,id=hvc0,path=$hvc0`" -device virtconsole,chardev=hvc0 " +
     "-chardev `"file,id=hvc1,path=$hvc1`" -device virtconsole,chardev=hvc1 " +
     "-chardev null,id=modem -device virtserialport,chardev=modem,name=modem,bus=vser0.0 " +
     "-kernel `"$kernel`" -initrd `"$initrd`" -append `"$app`" " +
     "-chardev socket,id=ser0,host=127.0.0.1,port=7002,server=on,wait=off -serial chardev:ser0 " +
     "-drive `"if=none,id=system,file=$system,format=raw,cache=unsafe,snapshot=on`" -device virtio-blk-pci,drive=system,addr=05.0 " +
     "-drive `"if=none,id=vendor,file=$vendor,format=raw,cache=unsafe,snapshot=on`" -device virtio-blk-pci,drive=vendor,addr=06.0 " +
     "-drive `"if=none,id=userdata,file=$userdata,format=qcow2,cache=unsafe,discard=unmap,snapshot=off`" -device virtio-blk-pci,drive=userdata,addr=07.0 " +
     "-drive `"if=none,id=metadata,file=$metadata,format=raw,cache=unsafe,snapshot=off`" -device virtio-blk-pci,drive=metadata,addr=08.0 " +
     "-device virtio-vsock-pci,guest-cid=77,disable-legacy=on,addr=09.0 " +
     "-device virtio-keyboard-pci,addr=0a.0 " +
     "-device goldfish_address_space,addr=0b.0 " +
     "-device virtio-multitouch-pci,serial=local:0,addr=0c.0 " +
     "-netdev user,id=mynet,hostfwd=tcp:127.0.0.1:15555-10.0.2.16:5555 -device virtio-net-pci,netdev=mynet " +
     $extraInputPart + $balloonPart
Set-Content (Join-Path $log 'cmdline.txt') $a -Encoding UTF8
$env:PATH = "$bin;" + $env:PATH
$console = Join-Path $log 'qemu-out.txt'
$errf = Join-Path $log 'qemu-err.txt'
foreach ($f in @($console, $errf)) { if (Test-Path $f) { Remove-Item $f -Force } }
$p = Start-Process $exe -ArgumentList $a -WorkingDirectory $bin -RedirectStandardOutput $console -RedirectStandardError $errf -PassThru -WindowStyle Hidden
Write-Host ("pid=" + $p.Id + " started")
$t = 0
while (($WaitSec -le 0 -or $t -lt $WaitSec) -and -not $p.HasExited) { Start-Sleep -Seconds 2; $t += 2; $p.Refresh() }
if ($p.HasExited) {
    Write-Host ("EXITED after " + $t + "s code=" + $p.ExitCode)
} else {
    Write-Host ("alive at " + $t + "s (WaitSec timeout; stopping own pid only)")
    Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 2
}
Write-Host 'done'
