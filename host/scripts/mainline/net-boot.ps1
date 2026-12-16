# net-boot.ps1 —— run-p0-lc2.ps1 -AutoNet 时自动调用：
# 等 guest 串口(7002)起来 → 跑 adb-enable.ps1（拉 eth0 + 路由 + ip rule + adb connect）
param(
    [int]$TimeoutSec = 150,
    [int]$SerialPort = 7002
)
$deadline = (Get-Date).AddSeconds($TimeoutSec)
$ok = $false
while ((Get-Date) -lt $deadline) {
    $c = New-Object System.Net.Sockets.TcpClient
    try { $c.Connect('127.0.0.1', $SerialPort); $c.Close(); $ok = $true; break }
    catch { $c.Close(); Start-Sleep -Seconds 2 }
}
if (-not $ok) { "[net-boot] serial $SerialPort never came up"; exit 1 }
Start-Sleep -Seconds 8
for ($i=0; $i -lt 6; $i++) { & "$PSScriptRoot\adb-enable.ps1" -SerialPort $SerialPort; if ($LASTEXITCODE -eq 0) { break }; Start-Sleep -Seconds 5 }
"[net-boot] done"
