# P0 阶段1 联调：本树 QEMU 11(MSVC) + API34(default/x86_64, HWC3) 镜像
# 2026-12-16 转正：主线改为 GSI(android16 user) + KernelSU 内核（system/vendor/initrd/kernel/userdata
# 来自 branches\gsi-ksu 与 ksu-common\kernel-ranchu-ksu；换回旧主线见 H:\WSA-Rebuild-Backups\2026-12-16-mainline-api36-before-gsi-promote）
# 设备：virtio-blk ×4 + goldfish_fb/pipe/sync/events（本阶段必要集）
# WaitSec: >0 = 存活满此时长后强杀退出（仅调试脚本用）；<=0 = 不限时，等 QEMU 自己退出再收尾
param([int]$WaitSec = 0, [string]$Gpu = 'none', [switch]$Vnc, [switch]$InputTablet, [switch]$Bluetooth, [switch]$KernelIrqchip, [switch]$AutoNet)
$img  = 'F:\WorkBuddy\WSArebuild\output\p0\api36\sdk\system-images\android-36\default\x86_64'
$bios = 'F:\WorkBuddy\WSArebuild\deliverables\B10\x64win-r9\share\qemu'
$run  = 'F:\WorkBuddy\WSArebuild\output\p0\api36\run\s1'
$log  = 'F:\WorkBuddy\WSArebuild\output\p0\api36\log'
$initrd = 'F:\WorkBuddy\WSArebuild\output\p0\api36\initrd-36s3'
$bin  = 'F:\WorkBuddy\WSArebuild\MSVC-PATH-TICKETS\work\T1\qemu-src-msvc\build\qemu-system-x86_64.exe'
# 官方 emulator 走 -android-hw 生成 bootconfig（emu-verbose.txt 第 701 行起的 "Android bootconfig" 段）。
# 我们没有 -android-hw，就按官方把同一批 androidboot.* 直接写进内核 cmdline（init 同样映射到 ro.boot.*）。
# 官方实测也是开着串口的（-serial con: + console=ttyS0,38400 + earlyprintk=ttyS0），
# 所以默认保留；P0_SERIAL_CONSOLE=0 可关掉对照。
$consolePart = if ($env:P0_SERIAL_CONSOLE -eq '0') { "console=ttynull" } else { "console=ttyS0,115200" } # §43: 115200 (16550 max); was 38400 -- wire time on every manager serial command
$androidConsole = if ($env:P0_SERIAL_CONSOLE -eq '0') { "androidboot.console=ttynull" } else { "androidboot.console=ttyS0" }
# A/B overrides (defaults preserve historical behavior):
$clocksource = if ($env:P0_CLOCKSOURCE) { $env:P0_CLOCKSOURCE } else { 'pit' }
$guestVsync  = if ($env:P0_GUEST_VSYNC) { $env:P0_GUEST_VSYNC } else { '120' }
$flushInterval = if ($env:P0_FLUSH_INTERVAL) { $env:P0_FLUSH_INTERVAL } else { '800' }
$extraAppend = if ($env:P0_EXTRA_APPEND) { $env:P0_EXTRA_APPEND } else { '' }
# P0_QEMU_SMP_CORES / P0_QEMU_MEM_MB: injected by p0mgr (settings.json -> env).
# launch-36-s3f.ps1 clears P0_SMP_CORES, so the P0_QEMU_* names survive the hop.
# Defaults preserve historical behavior (4 cores / 3072 MB).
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
        # P0 wifi：照官方——模块一个 radio 都不建（官方 guest 读到 radios=0），
        # radio 由 guest 内 /vendor/bin/mac80211_create_radios（init.ranchu-net.sh）
        # 用 mac_prefix 建出 wlan0 02:15:b2:00:00:00；
        # mac_prefix 由 host 走 qemud:boot-properties 送 vendor.net.wifi_mac_prefix
        # （见 hw\misc\p0_qemud_service.cpp）。
        "mac80211_hwsim.radios=0 $extraAppend " +
        "androidboot.hardware.vulkan=ranchu androidboot.qemu.virtiowifi=1 androidboot.qemu.settings.system.screen_off_timeout=2147483647 androidboot.qemu.hwcodec.avcdec=2 androidboot.qemu.hwcodec.hevcdec=2 androidboot.qemu.hwcodec.vpxdec=2 androidboot.qemu.camera_hq_edge_processing=0 androidboot.qemu.camera_protocol_ver=1 androidboot.qemu.cpuvulkan.version=4206592 androidboot.qemu.adb.pubkey=QAAAAMGv2/u/n6+AvjGDT0G6WRYvrXAl5EhgXTxkzhouwvoCzx8zfaWuZws/cm03s1qQ25XWMr+mN4Ci6uBTC+/SXL1t00Byny8GYnj9KZlOrIu8hsHuBJisbzKAxM5OnNVNXXhYGsFuepwnh7JoB4bcBEQEySBNhfbYI15Zo3xhJV4RAZj0pdXzciqjKJyn1p25ePnuGmYQRPXWyahWvrl85YTgdqdbbT8QYU/fLwbS+TWp993dz9bt9ReRZfGsAS5UDbXeWRvXZypW5Ixt/woTAccJv0X2FGElqmSii1hSZpP6xXcWLA5o9Yp8S+GUdWgowPBBU6WDIKxwhvUQwOV3G9HxjJ/cp1Z77uWiLaiO+rIm+qTHhQloDPBHziXuHZ8/2ipFC5O0evMXv5QAt96PVWsvNoYeiBxvT/PTc5X61F1nDxOrLMlgYpn4B0dvgcYjh9Sp/sMmO/6igeLMaQgMzlBisz3ArSyf+yIpN/TeYweUuZ2Qem1X4K+6628xicBNeWAUVjtN8lYapfaFLFhmqxekH3p+IkegFjX7gkcvnVJibcmQtz+VXMnRHy6gpz4wbz6618vAOctInQdno7DECbbJARZs6vouQodGzkpA00w3r6He+M+0qd4cCAEgtLugrScYP5sdgyIu2tfimIw/0C3vxCczBacgavFAtcc464dsUiQg2QEAAQA= bootconfig "
# P0 P3.5：照官方补 guest logcat 通道。guest 端 /vendor/etc/init/hw/init.ranchu.rc 里是
#   service goldfish-logcat /system/bin/logcat -f /dev/hvc1 ${ro.boot.logcat}
# 官方用 virtio-serial-pci + virtconsole(forhvc0/forhvc1) 把 hvc1 上的 logcat 送出主机；
# 本树此前没有 virtio-serial 控制器，guest 里没有 /dev/hvc1 → logcat 服务起 4 次即退，
# 因此看不到 SurfaceFlinger 的 abort 原因。这里把 hvc1 直接接到文件 chardev。
$logcatFile = "F:\WorkBuddy\WSArebuild\output\p0\api36\log\guest-logcat.txt"
if(Test-Path $logcatFile){ Remove-Item $logcatFile -Force }
$serialPart = "-chardev file,id=forhvc0,path=F:/WorkBuddy/WSArebuild/output/p0/api36/log/guest-hvc0.txt " +
              "-chardev file,id=forhvc1,path=F:/WorkBuddy/WSArebuild/output/p0/api36/log/guest-logcat.txt " +
              # P0_VSOCK_LEGACY=1：允许 legacy PCI（走 INTx 而不是 MSI-X）。
              # 用于对照实验：若 MSI-X 中断没真正打到 guest，guest 只能自己轮询，
              # gfx 每命令往返就会出现 ~20ms 的固定延迟。
              "-device virtio-vsock-pci,guest-cid=77" + $(if ($env:P0_VSOCK_LEGACY) { "" } else { ",disable-legacy=on" }) + " " +
"-device virtio-serial-pci,ioeventfd=off,bus=pcie.0,addr=0x9,id=vser0 " +
              "-device virtconsole,chardev=forhvc0 -device virtconsole,chardev=forhvc1 " +
# 官方 modem 端口：-chardev socket,...id=modem -device virtserialport,chardev=modem,name=modem
# 本树无 netsim/AT 后端，chardev 用 null 让 /dev/modem 端口存在即可。
              "-chardev null,id=modem -device virtserialport,chardev=modem,name=modem,bus=vser0.0 "
# 官方：-chardev netsim,id=bluetooth -device virtserialport,chardev=bluetooth,name=bluetooth
# guest 侧 bt_vhci_forwarder 打开 /dev/bluetooth0（由 name=bluetooth 的 virtio-serial port 生成）。
# 本树无 netsim chardev 后端，先用 null 让端口存在。
# 假 HCI 后端（fhci.py）自动拉起：guest 的 bt 栈没有 HCI 传输会初始化超时并 abort，
# 表现为 com.android.bluetooth 反复崩 + "Bluetooth keeps stopping" 弹窗。
if ($Bluetooth) {
  $up = $false
  try { $c = New-Object Net.Sockets.TcpClient; $c.Connect('127.0.0.1',7001); $up = $true; $c.Close() } catch { $up = $false }
  if (-not $up) {
    Start-Process python -ArgumentList 'fhci.py' -WorkingDirectory $PSScriptRoot -WindowStyle Hidden -RedirectStandardOutput "$PSScriptRoot\log\fhci.txt" -RedirectStandardError "$PSScriptRoot\log\fhci-err.txt"
    Start-Sleep -Seconds 2
  }
}
$btPart = if ($Bluetooth) { "-chardev socket,id=bluetooth,host=127.0.0.1,port=7001 -device virtserialport,chardev=bluetooth,name=bluetooth " } else { "" }
$inputDev = if ($env:P0_INPUT_DEV) { $env:P0_INPUT_DEV } elseif ($InputTablet) { "virtio-tablet-pci" } else { "virtio-multitouch-pci,serial=local:0" }
$inputPart = if ($inputDev) { "-device $inputDev,bus=pcie.0,addr=0xa " } else { "" }
# M4 探路：P0_MULTI_INPUT=1 时按 P0_MAX_OUTPUTS 生成其余屏的触摸设备(serial=local:1..，地址自动分配)
$extraInputPart = ""
if ($env:P0_MULTI_INPUT) {
  $extraCount = 3
  if ($env:P0_MAX_OUTPUTS) { $extraCount = [Math]::Max(0, [int]$env:P0_MAX_OUTPUTS - 1) }
  # NOTE: no addr= here.  Unpinned devices must come AFTER all pinned ones on
  # the command line (appended at the end of $a below): QEMU's PCI auto-assign
  # fills the lowest free slots in realize order, so an unpinned device early
  # in the line steals a later device's pinned slot (observed: slot 3 blk!).
  for ($i = 1; $i -le $extraCount; $i++) { $extraInputPart += "-device virtio-multitouch-pci,serial=local:$i " }
}
# hostfwd 宿主侧端口可经 P0_HOSTFWD_BASE 覆盖（默认 5555/5554 不变；guest 侧端口不变）。
# 本机代理软件会临时占用 5554 导致 bind 失败时可设 15555 绕开。必须在 $officialPart 之前定义。
$hostFwdBase = if ($env:P0_HOSTFWD_BASE) { [int]$env:P0_HOSTFWD_BASE } else { 5555 }
# guest 实际 IP 可经 P0_GUEST_IP 指定（wlan0 经 slirp DHCP 拿到 .16，默认转发目标 .15 无人监听）
$guestIpPart = if ($env:P0_GUEST_IP) { "$($env:P0_GUEST_IP):" } else { "" }
# 照官方补齐设备（官方 cmdline 有、我们此前没有）：
#   -device virtio-rng-pci / -netdev user,id=mynet -device virtio-net-pci /
#   -chardev null,id=modem -device virtserialport,chardev=modem,name=modem
# 官方另有 virtio-wifi-pci / virtio-snd-pci / goldfish_pstore，本树暂缺源码，单列移植任务。
$officialPart = if ($env:P0_NO_OFFICIAL_DEV) { "" } else {
  "-device virtio-rng-pci " +
"-netdev user,id=mynet,hostfwd=tcp:127.0.0.1:${hostFwdBase}-${guestIpPart}5555,hostfwd=tcp:127.0.0.1:$($hostFwdBase-1)-${guestIpPart}5554 -device virtio-net-pci,netdev=mynet,bus=pcie.0,addr=0xc " +
# 方案3 M2：virtio-wifi（mac80211_hwsim）设备，网卡 id 沿用官方的 virtio-wifi
"$(if ($env:P0_NO_WIFI) { '' } else { '-device virtio-wifi-pci,bus=pcie.0,addr=0xd,disable-legacy=on ' })" +
# 官方：-device goldfish_pstore,addr=0xff018000,size=0x10000,file=<avd>\data\misc\pstore\pstore.bin
# 配合 -append 里的 ramoops.mem_address/memmap，让 guest 的 ramoops 落盘到宿主机
  "-device goldfish_pstore,addr=0xff018000,size=0x10000,file=F:/WorkBuddy/WSArebuild/output/p0/api36/run/s1/pstore.bin "
}
# 官方 -netdev user + virtio-net-pci：已补 libslirp（clang-cl 构建 subprojects/slirp），A5 关闭。
# M4 路线B S0/S1：P0_MAX_OUTPUTS=2 时多 scanout（默认空=单显示基线不变）
$maxOutputsPart = if ($env:P0_MAX_OUTPUTS) { ",max_outputs=$($env:P0_MAX_OUTPUTS)" } else { "" }
$gpuPart = if ($Gpu -eq 'gfxstream') { "-device virtio-gpu-gfxstream-pci,bus=pcie.0,addr=0x8,id=vga$maxOutputsPart " } else { "" }
# 实验开关：kernel-irqchip=on（对照 P0_IRQCHIP=1 或 -KernelIrqchip）
$accelPart = if ($KernelIrqchip -or $env:P0_IRQCHIP) { "-accel whpx,kernel-irqchip=on " } else { "-accel whpx " }
# 官方：-mem-path <avd>\snapshots\default_boot\ram.img（把 guest RAM 映射到文件）。
# 本树已移植 Windows 版 memory-backend-file（CreateFileMapping），-mem-path 可用；
# 但 2026-12-06 实测：带 -mem-path 时 nvoglv64 崩溃明显更早（启动期就崩，60-80s），
# 不带时能到 launcher。故默认关闭，验证用 P0_MEMPATH=1 打开。
$memPart = if ($env:P0_MEMPATH) { "-mem-path $run/ram.img " } else { "" }
if ($env:P0_MEMPATH) { Remove-Item "$run/ram.img" -Force -ErrorAction SilentlyContinue }
$a = "-L $bios -M q35 " + $accelPart + "-cpu android64 -smp cores=$smpCores -m $qemuMemMb " + $memPart + "-nodefaults -vga none " + $(if ($Vnc) { "-vnc 127.0.0.1:1 " } else { "-display none " }) + $gpuPart + $inputPart + $officialPart +     "-kernel $img/kernel-ranchu -initrd $initrd -append `"$app`" " +
     "$(if ($env:P0_SERIAL_SOCKET) { '-chardev socket,id=ser0,host=127.0.0.1,port=7002,server=on,wait=off -device isa-serial,chardev=ser0 ' } else { '-chardev file,id=ser0,path=F:/WorkBuddy/WSArebuild/output/p0/api36/log/console-stream.txt -device isa-serial,chardev=ser0 ' })" + $serialPart + $btPart +
     "-drive if=none,id=system,file=$img/system.img,read-only=on,format=raw -device virtio-blk-pci,drive=system,modern-pio-notify=on,bus=pcie.0,addr=0x3 " +
     "-drive if=none,id=cache,file=$run/cache.img.qcow2,format=qcow2,cache=unsafe,overlap-check=none,l2-cache-size=1048576 -device virtio-blk-pci,drive=cache,modern-pio-notify=on,bus=pcie.0,addr=0x4 " +
     "-drive if=none,id=userdata,file=$run/ud-base.raw,format=raw,cache=unsafe -device virtio-blk-pci,drive=userdata,modern-pio-notify=on,bus=pcie.0,addr=0x5 " +
     "-drive if=none,id=encrypt,file=$run/encryptionkey.img,format=raw -device virtio-blk-pci,drive=encrypt,modern-pio-notify=on,bus=pcie.0,addr=0x6 " +
     "-drive if=none,id=vendor,file=F:/WorkBuddy/WSArebuild/output/p0/api36/vendor-patched120.img,read-only=on,format=raw -device virtio-blk-pci,drive=vendor,modern-pio-notify=on,bus=pcie.0,addr=0x7 " +
     "-monitor tcp:127.0.0.1:14455,server,nowait -qmp tcp:127.0.0.1:14466,server,nowait " + $extraInputPart + "-device virtio-keyboard-pci "
Set-Content "$log\p0-s1-cmdline.txt" $a -Encoding UTF8
# 运行时 DLL：官方 emulator lib64 / T3-lite 静态层
# 宿主 GL 驱动避坑：NVIDIA 的"线程化优化"在多线程 GL（gfxstream PostWorker + UI 线程）下
# 会随机在 nvoglv64.dll+0xb97523 / +0xb9a515 处 AV。实测关掉后连续 3 次启动+150s 无崩溃。
$env:__GL_THREADED_OPTIMIZATIONS = '0'
$env:PATH = 'F:\WorkBuddy\WSArebuild\output\p0\emu\emulator\lib64;F:\WorkBuddy\WSArebuild\MSVC-PATH-TICKETS\work\T3-lite\build\host-common;F:\WorkBuddy\WSArebuild\MSVC-PATH-TICKETS\work\T3-lite\build\base;' + $env:PATH
# 版本统一（路线1）：优先加载我们自己从 gfxstream-src 编译的 libgfxstream_backend.dll
# （与 qemu 编译用的头文件同版本；官方 emulator 那颗是 aemu 5 参 initRenderer，ABI 对不上，
# 而且它的 EglGlobalInfo 在别的模块里，EGL-on-EGL 打不开）。P0_GFX_DLL=official 可回退。
$ownGfx = 'F:\WorkBuddy\WSArebuild\output\p0\gfxstream-own'
if ((Test-Path "$ownGfx\libgfxstream_backend.dll") -and ($env:P0_GFX_DLL -ne 'official')) {
  $env:PATH = "$ownGfx;" + $env:PATH
}
# 与官方对齐的 GL 后端：官方在 Windows 上用 ANGLE（lib64\gles_angle，GLES→D3D11）
# 或 SwiftShader（lib64\gles_swiftshader），二者都由 gfxstream 里 LoadLibrary("libEGL.dll") 加载；
# 我们此前 PATH 里没有这两个目录，gfxstream 退回到桌面 GL（原生 nvoglv64），
# 于是出现 nvoglv64+0xb97523 / +0x63880d 的空指针写崩溃。
# P0_GLES=angle|swiftshader 选择；设 P0_GLES=native 则保持旧的桌面 GL（仅用于复现崩溃）。
$glesDir = switch ($env:P0_GLES) {
  'swiftshader' { 'gles_swiftshader' }
  'native'      { '' }
  default       { 'gles_angle' }
}
if ($glesDir) { $env:PATH = "F:\WorkBuddy\WSArebuild\output\p0\emu\emulator\lib64\$glesDir;" + $env:PATH }
# 路线1（照官方）：官方 emugl_config 对 hw.gpu.mode=*_indirect 设 ANDROID_EGL_ON_EGL=1，
# gfxstream 的 virtio-gpu frontend（stream_renderer_init）就是靠这个环境变量
# 把 EglOnEgl 打开（日志里 "EglOnEgl: disabled/enabled (… || ANDROID_EGL_ON_EGL)==1"）。
# 打开后 gfxstream 用 LoadLibrary("libEGL.dll") 加载上面选的 gles_angle / gles_swiftshader，
# 不再走桌面 WGL（nvoglv64）。P0_EGL2EGL=0 可退回桌面 GL。
if ($env:P0_EGL2EGL -ne '0' -and $glesDir) { $env:ANDROID_EGL_ON_EGL = '1' } else { Remove-Item Env:ANDROID_EGL_ON_EGL -ErrorAction SilentlyContinue }
$console = "$log\p0-s1-console.txt"; $errf = "$log\p0-s1-err.txt"
foreach($f in @($console,$errf)){ if(Test-Path $f){ Remove-Item $f -Force } }
$p = Start-Process $bin -ArgumentList $a -RedirectStandardOutput $console -RedirectStandardError $errf -PassThru -WindowStyle Hidden
"pid=$($p.Id) started"
if ($AutoNet) { Start-Process (Join-Path $PSHOME 'pwsh.exe') -ArgumentList '-NoProfile','-File',"$PSScriptRoot\net-boot.ps1" -WindowStyle Hidden -RedirectStandardOutput "$log\net-boot.txt" -RedirectStandardError "$log\net-boot-err.txt" }
# P0 wifi：让 WiFi 侧网络由 framework 的 IpClient 负责（完整 LinkProperties：
# 默认路由 10.0.2.2、DNS 10.0.2.3，与官方一致）。vendor 的 dhcpclient_wifi 会抢租约
# 且只设地址（--no-gateway），所以开机后把它停掉。见 wifi-prep.ps1 顶部说明。
if ($env:P0_AUTO_WIFI -ne '0') {
  Start-Process (Join-Path $PSHOME 'pwsh.exe') -ArgumentList '-NoProfile','-File',"$PSScriptRoot\wifi-prep.ps1" -WindowStyle Hidden -RedirectStandardOutput "$log\wifi-prep.txt" -RedirectStandardError "$log\wifi-prep-err.txt"
}
$t = 0
while (($WaitSec -le 0 -or $t -lt $WaitSec) -and -not $p.HasExited) { Start-Sleep -Seconds 2; $t += 2 }
if ($p.HasExited) {
  "EXITED after ${t}s code=$($p.ExitCode) (hex=0x{0:X8})" -f ([int64]$p.ExitCode -band 0xFFFFFFFF)
} else {
  "alive at ${t}s (WaitSec timeout reached; stopping)"
}
Write-Output '--- boot markers ---'
Select-String -Path $console -Pattern 'Boot completed|boot completed|goldfish|Goldfish|hwcomposer|HWC|composer|sync|vendor|Failed|failed|panic|Kernel panic|init:' -ErrorAction SilentlyContinue |
  Select-Object -Last 60 | ForEach-Object { $_.Line.Substring(0,[Math]::Min(200,$_.Line.Length)) }
Get-Process -Id $p.Id -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Seconds 2
# task 3: do NOT kill every qemu-system-x86_64 by name here -- a stop+restart
# can spawn the next QEMU while this old watchdog is still in its post-exit
# cleanup, and a blanket kill would take the newly launched instance down
# (observed: start/restart right after graceful stop failed with no QEMU).
"done"
















