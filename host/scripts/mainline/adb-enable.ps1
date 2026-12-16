# adb-enable.ps1 —— 让宿主的 adb 通过 QEMU slirp 的 user 网络接到 guest adbd
#
# 前提（run-p0-lc2.ps1 已带上）：
#   -netdev user,id=mynet,hostfwd=tcp:127.0.0.1:5555-:5555 -device virtio-net-pci,netdev=mynet,...
#
# 为什么还需要这一步：这套 AVD 的 eth0 开机是 DOWN 的，Android 的 netd
# 也没有给 eth0 建路由，结果 slirp 从 10.0.2.15 收不到回包，adb 一直 offline。
# 这里用串口 + su 把 eth0 拉起来、补一条主表规则（guest 侧，开机后执行一次，
# 不受重启影响的部分会随 userdata 保留，但每次新实例仍需执行）。
#
# 用法： pwsh -NoProfile -File .\adb-enable.ps1 [-Port 5555] [-Adb .\emu\platform-tools\adb.exe]

param(
    [int]$SerialPort = 7002,
    [int]$AdbPort = 5555,
    [string]$Adb = (Join-Path (Split-Path -Parent $PSScriptRoot) 'tools\platform-tools\adb.exe')
)

$ErrorActionPreference = 'Stop'

function Invoke-Guest([System.Net.Sockets.TcpClient]$c, [string]$cmd, [int]$waitMs = 1800) {
    $s = $c.GetStream()
    $buf = [System.Text.Encoding]::ASCII.GetBytes($cmd + "`r`n")
    $s.Write($buf, 0, $buf.Length); $s.Flush()
    Start-Sleep -Milliseconds $waitMs
    $sb = New-Object System.Text.StringBuilder
    while ($s.DataAvailable) {
        $tmp = New-Object byte[] 65536
        $n = $s.Read($tmp, 0, $tmp.Length)
        if ($n -le 0) { break }
        [void]$sb.Append([System.Text.Encoding]::UTF8.GetString($tmp, 0, $n))
    }
    return $sb.ToString()
}

$client = New-Object System.Net.Sockets.TcpClient
try { $client.Connect('127.0.0.1', $SerialPort) } catch { Write-Host '[adb-enable] serial not ready'; exit 2 }
Start-Sleep -Milliseconds 300

$steps = @(
    "su 0 sh -c 'ip link set eth0 up' </dev/null >/dev/null 2>&1",
    "su 0 sh -c 'ip addr add 10.0.2.15/24 dev eth0' </dev/null >/dev/null 2>&1",
    "su 0 sh -c 'ip rule add pref 9000 from all lookup main' </dev/null >/dev/null 2>&1",
    "su 0 sh -c 'ip route add default via 10.0.2.2 dev eth0' </dev/null >/dev/null 2>&1"
)
foreach ($s in $steps) { [void](Invoke-Guest $client $s 1200) }
$state = Invoke-Guest $client "ip addr show eth0 </dev/null 2>&1 | head -4" 1500
$client.Close()

Write-Host "[adb-enable] guest eth0:" -ForegroundColor Cyan
$state.Split("`n") | Where-Object { $_ -match 'eth0|inet ' } | ForEach-Object { Write-Host ("  " + $_.Trim()) }

if (-not (Test-Path $Adb)) { throw "adb not found: $Adb" }
& $Adb disconnect "127.0.0.1:$AdbPort" 2>&1 | Out-Null
Start-Sleep -Milliseconds 500
& $Adb connect "127.0.0.1:$AdbPort" 2>&1 | Write-Host
Start-Sleep -Seconds 2
& $Adb devices | Write-Host
$probe = & $Adb -s "127.0.0.1:$AdbPort" shell 'echo ADB_OK' 2>&1
Write-Host "[adb-enable] probe: $probe"
if ($probe -match 'ADB_OK') { Write-Host '[adb-enable] OK' -ForegroundColor Green }
else { Write-Host '[adb-enable] still not usable, retry after boot settles' -ForegroundColor Yellow }
