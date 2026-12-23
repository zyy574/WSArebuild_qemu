# x64 mainline (QEMU 11 MSVC + API36 GSI + KernelSU kernel) run script.
# Relocatable: every path is derived from $root = release root (parent of api36).
# QEMU file arguments are relative to $root because QEMU is started with
# -WorkingDirectory $root; this avoids quoting problems with spaces in the
# extraction path.
param([int]$WaitSec = 0, [string]$Gpu = 'none', [switch]$Vnc, [switch]$InputTablet, [switch]$Bluetooth, [switch]$KernelIrqchip, [switch]$AutoNet)

$root   = Split-Path -Parent $PSScriptRoot
$img    = Join-Path $root 'images'
$bios   = Join-Path $root 'share\qemu'
$run    = Join-Path $root 'run'
$log    = Join-Path $root 'log'
$binDir = Join-Path $root 'bin'
$avd    = Join-Path $root 'avd'
$initrd = Join-Path $img 'initrd-36s3'
$bin    = Join-Path $binDir 'qemu-system-x86_64.exe'
$scriptDir = $PSScriptRoot
foreach ($d in @($run, $log, $avd)) { New-Item -ItemType Directory -Force -Path $d | Out-Null }
if (-not (Test-Path -LiteralPath $bin)) { throw "qemu executable not found: $bin" }
# Scheme 1 sparse userdata: single qcow2 seed (no backing chain), host grows
# virtual size to P0_DATA_MAX_GB; guest ext4 is grown once after boot.
$udSeed = Join-Path $img 'ud-seed.qcow2'
$udRun = Join-Path $run 'ud-userdata.qcow2'
$qemuImg = Join-Path $binDir 'qemu-img.exe'
if (-not (Test-Path -LiteralPath $udSeed)) { throw "userdata seed image not found: $udSeed" }
if (-not (Test-Path -LiteralPath $qemuImg)) { throw "qemu-img not found: $qemuImg" }
$dataMaxRaw = if ($env:P0_DATA_MAX_GB) { $env:P0_DATA_MAX_GB } else { '64' }
if ($dataMaxRaw -notmatch '^\d+$' -or [int]$dataMaxRaw -lt 8 -or [int]$dataMaxRaw -gt 512) {
  throw "P0_DATA_MAX_GB must be an integer between 8 and 512 (GiB), got '$dataMaxRaw'"
}
$dataMaxGb = [int]$dataMaxRaw
if (-not (Test-Path -LiteralPath $udRun)) { Copy-Item -LiteralPath $udSeed -Destination $udRun -Force }
function Get-UdVirtualSize([string]$p) {
  $raw = (& $qemuImg info --output=json $p 2>&1 | Out-String)
  if ($LASTEXITCODE -ne 0 -or -not $raw) { throw "qemu-img info failed: $raw" }
  return [uint64](($raw | ConvertFrom-Json).'virtual-size')
}
$udCur = Get-UdVirtualSize $udRun
$udTarget = [uint64]$dataMaxGb * 1GB
if ($udCur -lt $udTarget) {
  & $qemuImg resize -f qcow2 $udRun ("{0}G" -f $dataMaxGb) | Out-Null
  if ($LASTEXITCODE -ne 0) { throw "qemu-img resize failed: $udRun" }
  $udCur = Get-UdVirtualSize $udRun
} elseif ($udCur -gt $udTarget) {
  Write-Warning ("userdata virtual capacity {0:N1} GiB exceeds P0_DATA_MAX_GB={1}; shrink requires reset (delete {2}); keeping current size." -f ($udCur/1GB), $dataMaxGb, $udRun)
}
$udPhys = (Get-Item -LiteralPath $udRun).Length
$dataLine = ("DATA cap_gb={0} virtual_gb={1:N1} physical_mb={2:N1} path={3}" -f $dataMaxGb, ($udCur/1GB), ($udPhys/1MB), $udRun)
Write-Output $dataLine
Set-Content -LiteralPath (Join-Path $log 'data-cap.txt') -Value $dataLine -Encoding UTF8

$consolePart = if ($env:P0_SERIAL_CONSOLE -eq '0') { "console=ttynull" } else { "console=ttyS0,115200" }
$androidConsole = if ($env:P0_SERIAL_CONSOLE -eq '0') { "androidboot.console=ttynull" } else { "androidboot.console=ttyS0" }
$clocksource = if ($env:P0_CLOCKSOURCE) { $env:P0_CLOCKSOURCE } else { 'hpet' }
$guestVsync  = if ($env:P0_GUEST_VSYNC) { $env:P0_GUEST_VSYNC } else { '120' }
$flushInterval = if ($env:P0_FLUSH_INTERVAL) { $env:P0_FLUSH_INTERVAL } else { '800' }
$extraAppend = if ($env:P0_EXTRA_APPEND) { $env:P0_EXTRA_APPEND } else { '' }
# C1: goldfish host media service is not wired/usable yet; do not advertise
# hwcodec decoders to the guest unless explicitly re-enabled for C2 testing.
$hwcodecPart = if ($env:P0_HWCODEC -eq '1') { "androidboot.qemu.hwcodec.avcdec=2 androidboot.qemu.hwcodec.hevcdec=2 androidboot.qemu.hwcodec.vpxdec=2 " } else { "" }
$smpCores = if ($env:P0_QEMU_SMP_CORES) { $env:P0_QEMU_SMP_CORES } elseif ($env:P0_SMP_CORES) { $env:P0_SMP_CORES } else { '4' }
$qemuMemMb = if ($env:P0_QEMU_MEM_MB) { $env:P0_QEMU_MEM_MB } else { '3072' }
$app  = "8250.nr_uarts=1 clocksource=$clocksource no_timer_check $consolePart loop.max_part=7 " +
        "ramoops.mem_address=0xff018000 ramoops.mem_size=0x10000 memmap=0x10000`$0xff018000 printk.devkmsg=on log_buf_len=4194304 " +
        "$androidConsole androidboot.hardware=ranchu androidboot.qemu=1 " +
        "androidboot.qemu.avd_name=p0a androidboot.qemu.skin=1280x720 androidboot.qemu.vsync=$guestVsync " +
        "androidboot.hardware.gltransport=pipe androidboot.qemu.gltransport.name=pipe " +
        "androidboot.qemu.gltransport.drawFlushInterval=$flushInterval androidboot.opengles.version=196608 " +
        "androidboot.debug.hwui.renderer=skiagl androidboot.debug.sf.nobootanimation=1 " +
        "androidboot.dalvik.vm.heapsize=576m androidboot.logcat=*:I " +
        "androidboot.serialno=EMULATOR37X4X2X0 " +
        "mac80211_hwsim.radios=0 $extraAppend " +
        "androidboot.hardware.vulkan=ranchu androidboot.qemu.virtiowifi=1 androidboot.qemu.settings.system.screen_off_timeout=2147483647 $hwcodecPart androidboot.qemu.camera_hq_edge_processing=0 androidboot.qemu.camera_protocol_ver=1 androidboot.qemu.cpuvulkan.version=4206592 androidboot.qemu.adb.pubkey=QAAAAMGv2/u/n6+AvjGDT0G6WRYvrXAl5EhgXTxkzhouwvoCzx8zfaWuZws/cm03s1qQ25XWMr+mN4Ci6uBTC+/SXL1t00Byny8GYnj9KZlOrIu8hsHuBJisbzKAxM5OnNVNXXhYGsFuepwnh7JoB4bcBEQEySBNhfbYI15Zo3xhJV4RAZj0pdXzciqjKJyn1p25ePnuGmYQRPXWyahWvrl85YTgdqdbbT8QYU/fLwbS+TWp993dz9bt9ReRZfGsAS5UDbXeWRvXZypW5Ixt/woTAccJv0X2FGElqmSii1hSZpP6xXcWLA5o9Yp8S+GUdWgowPBBU6WDIKxwhvUQwOV3G9HxjJ/cp1Z77uWiLaiO+rIm+qTHhQloDPBHziXuHZ8/2ipFC5O0evMXv5QAt96PVWsvNoYeiBxvT/PTc5X61F1nDxOrLMlgYpn4B0dvgcYjh9Sp/sMmO/6igeLMaQgMzlBisz3ArSyf+yIpN/TeYweUuZ2Qem1X4K+6628xicBNeWAUVjtN8lYapfaFLFhmqxekH3p+IkegFjX7gkcvnVJibcmQtz+VXMnRHy6gpz4wbz6618vAOctInQdno7DECbbJARZs6vouQodGzkpA00w3r6He+M+0qd4cCAEgtLugrScYP5sdgyIu2tfimIw/0C3vxCczBacgavFAtcc464dsUiQg2QEAAQA= bootconfig "

$logcatFile = Join-Path $log 'guest-logcat.txt'
if (Test-Path -LiteralPath $logcatFile) { Remove-Item -LiteralPath $logcatFile -Force }
$serialPart = "-chardev file,id=forhvc0,path=log/guest-hvc0.txt " +
              "-chardev file,id=forhvc1,path=log/guest-logcat.txt " +
              "-device virtio-vsock-pci,guest-cid=77" + $(if ($env:P0_VSOCK_LEGACY) { "" } else { ",disable-legacy=on" }) + " " +
              "-device virtio-serial-pci,ioeventfd=off,bus=pcie.0,addr=0x9,id=vser0 " +
              "-device virtconsole,chardev=forhvc0 -device virtconsole,chardev=forhvc1 " +
              "-chardev null,id=modem -device virtserialport,chardev=modem,name=modem,bus=vser0.0 "

function Test-P0PortOpen([int]$port) {
  try { $c = New-Object Net.Sockets.TcpClient; $c.Connect('127.0.0.1',$port); $c.Close(); return $true } catch { return $false }
}

$btUp = $false
if ($Bluetooth) {
  $btUp = Test-P0PortOpen 7001
  if (-not $btUp) {
    $py = Get-Command python.exe -ErrorAction SilentlyContinue
    if (-not $py) { $py = Get-Command python -ErrorAction SilentlyContinue }
    if ($py) {
      try {
        Start-Process -FilePath $py.Source -ArgumentList 'fhci.py' -WorkingDirectory $scriptDir -WindowStyle Hidden -RedirectStandardOutput (Join-Path $log 'fhci.txt') -RedirectStandardError (Join-Path $log 'fhci-err.txt') -ErrorAction Stop
        for ($i = 0; $i -lt 10 -and -not $btUp; $i++) { Start-Sleep -Milliseconds 300; $btUp = Test-P0PortOpen 7001 }
      } catch { $btUp = $false }
    }
    if (-not $btUp) {
      $fhciPs1 = Join-Path $scriptDir 'fhci.ps1'
      if (Test-Path -LiteralPath $fhciPs1) {
        $psHost = (Get-Process -Id $PID).Path
        $argLine = '-NoProfile -ExecutionPolicy Bypass -File "' + $fhciPs1 + '"'
        try {
          Start-Process -FilePath $psHost -ArgumentList $argLine -WorkingDirectory $scriptDir -WindowStyle Hidden -RedirectStandardOutput (Join-Path $log 'fhci.txt') -RedirectStandardError (Join-Path $log 'fhci-err.txt') -ErrorAction Stop
          for ($i = 0; $i -lt 15 -and -not $btUp; $i++) { Start-Sleep -Milliseconds 300; $btUp = Test-P0PortOpen 7001 }
        } catch { $btUp = $false }
      }
      if (-not $btUp) {
        Write-Warning 'fake HCI backend not started; omitting Bluetooth chardev so QEMU can still start'
      }
    }
  }
}
$btPart = if ($Bluetooth -and $btUp) { "-chardev socket,id=bluetooth,host=127.0.0.1,port=7001 -device virtserialport,chardev=bluetooth,name=bluetooth " } else { "" }
$inputDev = if ($env:P0_INPUT_DEV) { $env:P0_INPUT_DEV } elseif ($InputTablet) { "virtio-tablet-pci" } else { "virtio-multitouch-pci,serial=local:0" }
$inputPart = if ($inputDev) { "-device $inputDev,bus=pcie.0,addr=0xa " } else { "" }
$extraInputPart = ""
if ($env:P0_MULTI_INPUT) {
  $extraCount = 3
  if ($env:P0_MAX_OUTPUTS) { $extraCount = [Math]::Max(0, [int]$env:P0_MAX_OUTPUTS - 1) }
  for ($i = 1; $i -le $extraCount; $i++) { $extraInputPart += "-device virtio-multitouch-pci,serial=local:$i " }
}
$hostFwdBase = if ($env:P0_HOSTFWD_BASE) { [int]$env:P0_HOSTFWD_BASE } else { 5555 }
$guestIpPart = if ($env:P0_GUEST_IP) { "$($env:P0_GUEST_IP):" } else { "" }
$officialPart = if ($env:P0_NO_OFFICIAL_DEV) { "" } else {
  "-device virtio-rng-pci " +
  "-netdev user,id=mynet,hostfwd=tcp:127.0.0.1:${hostFwdBase}-${guestIpPart}5555,hostfwd=tcp:127.0.0.1:$($hostFwdBase-1)-${guestIpPart}5554 -device virtio-net-pci,netdev=mynet,bus=pcie.0,addr=0xc " +
  "$(if ($env:P0_NO_WIFI) { '' } else { '-device virtio-wifi-pci,bus=pcie.0,addr=0xd,disable-legacy=on ' })" +
  "-device goldfish_pstore,addr=0xff018000,size=0x10000,file=run/pstore.bin "
}
$maxOutputsPart = if ($env:P0_MAX_OUTPUTS) { ",max_outputs=$($env:P0_MAX_OUTPUTS)" } else { "" }
$gpuPart = if ($Gpu -eq 'gfxstream') { "-device virtio-gpu-gfxstream-pci,bus=pcie.0,addr=0x8,id=vga$maxOutputsPart " } else { "" }
$accelPart = if ($KernelIrqchip -or $env:P0_IRQCHIP) { "-accel whpx,kernel-irqchip=on " } else { "-accel whpx " }
# mem-opt: virtio-balloon/free-page-reporting is disabled by default; enable only with P0_BALLOON=1.
$balloonPart = if ($env:P0_BALLOON -eq '1') { "-device virtio-balloon-pci,free-page-reporting=on,deflate-on-oom=on " } else { "" }
$memPart = if ($env:P0_MEMPATH) { "-mem-path run/ram.img " } else { "" }
if ($env:P0_MEMPATH) { Remove-Item (Join-Path $run 'ram.img') -Force -ErrorAction SilentlyContinue }
$a = "-L share/qemu -M q35 " + $accelPart + "-cpu android64 -smp cores=$smpCores -m $qemuMemMb " + $memPart + "-nodefaults -vga none " + $(if ($Vnc) { "-vnc 127.0.0.1:1 " } else { "-display none " }) + $gpuPart + $inputPart + $officialPart +
     "-kernel images/kernel-ranchu -initrd images/initrd-36s3 -append `"$app`" " +
     "$(if ($env:P0_SERIAL_SOCKET) { '-chardev socket,id=ser0,host=127.0.0.1,port=7002,server=on,wait=off -device isa-serial,chardev=ser0 ' } else { '-chardev file,id=ser0,path=log/console-stream.txt -device isa-serial,chardev=ser0 ' })" + $serialPart + $btPart +
     "-drive if=none,id=system,file=images/system.img,read-only=on,format=raw -device virtio-blk-pci,drive=system,modern-pio-notify=on,bus=pcie.0,addr=0x3 " +
     "-drive if=none,id=cache,file=run/cache.img.qcow2,format=qcow2,cache=unsafe,overlap-check=none,l2-cache-size=1048576 -device virtio-blk-pci,drive=cache,modern-pio-notify=on,bus=pcie.0,addr=0x4 " +
     "-drive if=none,id=userdata,file=run/ud-userdata.qcow2,format=qcow2,cache=unsafe,discard=unmap -device virtio-blk-pci,drive=userdata,modern-pio-notify=on,bus=pcie.0,addr=0x5 " +
     "-drive if=none,id=encrypt,file=run/encryptionkey.img,format=raw -device virtio-blk-pci,drive=encrypt,modern-pio-notify=on,bus=pcie.0,addr=0x6 " +
     "-drive if=none,id=vendor,file=images/vendor-patched120-hwc3.img,read-only=on,format=raw -device virtio-blk-pci,drive=vendor,modern-pio-notify=on,bus=pcie.0,addr=0x7 " +
     "-monitor tcp:127.0.0.1:14455,server,nowait -qmp tcp:127.0.0.1:14466,server,nowait " + $extraInputPart + "-device virtio-keyboard-pci " + $balloonPart
Set-Content -LiteralPath (Join-Path $log 'p0-s1-cmdline.txt') -Value $a -Encoding UTF8

$env:__GL_THREADED_OPTIMIZATIONS = '0'
if (-not $env:P0_GFX_HOST_LOG) { $env:P0_GFX_HOST_LOG = ((Join-Path $log 'p0-gfx-host.txt') -replace '\\','/') }
if (-not $env:P0_POST_DIR) { $env:P0_POST_DIR = ((Join-Path $log 'frames') -replace '\\','/') }
$env:PATH = "$binDir;" + $env:PATH
$glesDir = switch ($env:P0_GLES) {
  'swiftshader' { 'gles_swiftshader' }
  'native'      { '' }
  default       { 'gles_angle' }
}
if ($glesDir) {
  $glesPath = Join-Path $binDir $glesDir
  if (Test-Path -LiteralPath $glesPath) { $env:PATH = "$glesPath;" + $env:PATH }
}
if ($env:P0_EGL2EGL -ne '0' -and $glesDir) { $env:ANDROID_EGL_ON_EGL = '1' } else { Remove-Item Env:ANDROID_EGL_ON_EGL -ErrorAction SilentlyContinue }

$console = Join-Path $log 'p0-s1-console.txt'
$errf = Join-Path $log 'p0-s1-err.txt'
foreach ($f in @($console, $errf)) { if (Test-Path -LiteralPath $f) { Remove-Item -LiteralPath $f -Force } }
$p = Start-Process -FilePath $bin -ArgumentList $a -WorkingDirectory $root -RedirectStandardOutput $console -RedirectStandardError $errf -PassThru -WindowStyle Hidden
"pid=$($p.Id) started"
$psExe = (Get-Process -Id $PID).Path
if ($AutoNet) { Start-Process $psExe -ArgumentList ('-NoProfile -ExecutionPolicy Bypass -File "' + (Join-Path $scriptDir 'net-boot.ps1') + '"') -WorkingDirectory $root -WindowStyle Hidden -RedirectStandardOutput "$log\net-boot.txt" -RedirectStandardError "$log\net-boot-err.txt" }
if ($env:P0_MANAGED_BY_P0MGR -ne '1' -and $env:P0_AUTO_WIFI -ne '0') {
  Start-Process $psExe -ArgumentList ('-NoProfile -ExecutionPolicy Bypass -File "' + (Join-Path $scriptDir 'wifi-prep.ps1') + '"') -WorkingDirectory $root -WindowStyle Hidden -RedirectStandardOutput "$log\wifi-prep.txt" -RedirectStandardError "$log\wifi-prep-err.txt"
}
$t = 0
while (($WaitSec -le 0 -or $t -lt $WaitSec) -and -not $p.HasExited) { Start-Sleep -Seconds 2; $t += 2 }
if ($p.HasExited) {
  "EXITED after ${t}s code=$($p.ExitCode) (hex=0x{0:X8})" -f ([int64]$p.ExitCode -band 0xFFFFFFFF)
  if (Test-Path -LiteralPath $errf) {
    $errTail = Get-Content -LiteralPath $errf -ErrorAction SilentlyContinue | Select-Object -Last 20
    if ($errTail) { Write-Output '--- qemu stderr ---'; $errTail | ForEach-Object { Write-Output $_ } }
  }
} else {
  "alive at ${t}s (WaitSec timeout reached; stopping)"
}
Write-Output '--- boot markers ---'
Select-String -Path $console -Pattern 'Boot completed|boot completed|goldfish|Goldfish|hwcomposer|HWC|composer|sync|vendor|Failed|failed|panic|Kernel panic|init:' -ErrorAction SilentlyContinue |
  Select-Object -Last 60 | ForEach-Object { $_.Line.Substring(0,[Math]::Min(200,$_.Line.Length)) }
Get-Process -Id $p.Id -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Seconds 2
"done"
