# P0 wifi 自动准备 + 自检（照官方语义：WiFi 侧网络由 framework 的 IpClient 提供）
#
# 背景：官方镜像里 /vendor/etc/init/hw/init.ranchu.rc 在 ro.boot.qemu.virtiowifi=1 时
# 由 /vendor/bin/init.ranchu-net.sh 建 mac80211_hwsim radio，并
# `setprop ctl.start dhcpclient_wifi`（/vendor/bin/dhcpclient -i wlan0 --no-gateway）。
#
# Android 侧 Wifi IpClient 自己也会做 DHCP。两个客户端抢同一张网卡租约时，vendor 的
# dhcpclient 只设地址（--no-gateway、不经 netd）→ wlan0 有 10.0.2.16，但 LinkProperties
# 里没有默认路由、DNS 为空（`dumpsys dnsresolver` 显示 No DNS servers defined，
# `ping www.baidu.com` 解析失败）。停掉 vendor 的 dhcpclient_wifi 后，IpClient 拿到
# 完整租约：Routes 0.0.0.0/0 -> 10.0.2.2 wlan0、DnsAddresses 10.0.2.3（与官方一致）。
#
# 注意：本树串口是单客户端（-chardev socket,server=on），本脚本占用期间外部探针连不上，
# 所以它自己把自检结果写进 log\wifi-prep-report.txt。

param([int]$Port = 7002, [int]$ConnectTimeoutSec = 70)

$logDir = Join-Path (Split-Path -Parent $PSScriptRoot) 'log'
if (-not (Test-Path -LiteralPath $logDir)) { New-Item -ItemType Directory -Force -Path $logDir | Out-Null }
$report = Join-Path $logDir 'wifi-prep-report.txt'
function Log($s) { Add-Content -Path $report -Value ("[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss'), $s) }
Set-Content -Path $report -Value 'wifi-prep start'

# 1) 等串口
$c = $null
$deadline = (Get-Date).AddSeconds($ConnectTimeoutSec)
while ((Get-Date) -lt $deadline) {
  try {
    $c = New-Object Net.Sockets.TcpClient
    $c.Connect('127.0.0.1', $Port)
    if ($c.Connected) { break }
  } catch { Start-Sleep -Seconds 4 }
}
if (-not $c -or -not $c.Connected) { Log 'serial never came up'; exit 1 }
Log 'serial connected'

$s = $c.GetStream()
$s.ReadTimeout = 1500
$s.WriteTimeout = 3000

function Send($cmd) {
  $b = [Text.Encoding]::ASCII.GetBytes($cmd + "`r`n")
  $s.Write($b, 0, $b.Length)
}
function Drain($seconds) {
  $end = (Get-Date).AddSeconds($seconds)
  $buf = ''
  while ((Get-Date) -lt $end) {
    try {
      $n = $s.ReadByte()
      if ($n -ge 0) { $buf += [char]$n } else { Start-Sleep -Milliseconds 100 }
    } catch { Start-Sleep -Milliseconds 100 }
  }
  return $buf
}

Send "`r`n" | Out-Null
Drain 3 | Out-Null
Send "su 0 sh -c `"echo 1 > /proc/sys/kernel/printk`"" | Out-Null
Drain 2 | Out-Null

# 2) 反复压掉 vendor dhcpclient 并让框架连上 AndroidWifi
for ($i = 0; $i -lt 8; $i++) {
  Send "su 0 sh -c `"exec 0</dev/null 2>&1; setprop ctl.stop dhcpclient_wifi; cmd wifi connect-network AndroidWifi open 2>&1 | head -2`"" | Out-Null
  $out = Drain 6
  if ($out.Trim()) { Log ("round{0}: {1}" -f $i, ($out -replace "`r",'' -replace "`n",' | ')) }
}

# 2.4) 120Hz：新 userdata 默认 peak/min_refresh_rate 未设置，主屏 renderFrameRate 会锁 60。
#      持久写入一次（settings DB 重启保持，重复写幂等）。
Send "su 0 sh -c `"exec 0</dev/null >/dev/null 2>&1; settings put system peak_refresh_rate 120; settings put system min_refresh_rate 120`"" | Out-Null
$null = Drain 2
Log 'refresh-rate -> 120 (peak/min)'

# 2.5) 默认路由：vendor dhcpclient（--no-gateway）先抢到租约时，framework 的 IpClient 只在
#      LinkProperties 里挂着 0.0.0.0/0，netd 不把它落到内核路由表 → 只有 on-link 能通。
#      这里按官方网关 10.0.2.2 显式补一条（幂等，已存在会报 EEXIST 无副作用）。
Send "su 0 sh -c `"exec 0</dev/null 2>&1; ip route add default via 10.0.2.2 dev wlan0 2>/dev/null; ip route | head -3`"" | Out-Null
$out = Drain 5
if ($out.Trim()) { Log ("route: " + ($out -replace "`r",'' -replace "`n",' | ')) }

# 3) 自检
Start-Sleep -Seconds 6
Send "su 0 sh -c `"exec 0</dev/null 2>&1; ip addr show wlan0 | head -4; ip route; dumpsys dnsresolver 2>&1 | grep -A1 -m1 'DNS servers'; ping -c 1 -W 4 www.baidu.com 2>&1 | tail -3`"" | Out-Null
$res = Drain 25
Log '--- selfcheck ---'
foreach ($line in ($res -split "`r?`n")) {
  if ($line.Trim()) { Log $line.Trim() }
}
$c.Close()
