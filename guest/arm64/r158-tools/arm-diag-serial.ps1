# Serial-capture diag boot (run ON ARM, foreground SSH ok).
# Starts launch-36-s3f.ps1 headless, drains serial 7002 to log\serial-diag.txt
# for [-Sec], prints tail, then QMP quit + kill fallback.
param([int]$Sec = 240)
$ErrorActionPreference = 'Continue'
$root = Split-Path -Parent $PSScriptRoot
$log = Join-Path $root 'log'
New-Item -ItemType Directory -Force -Path $log | Out-Null
$env:P0_GFX_NO_WIN = '1'
$lp = Start-Process powershell -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $root 'api36\launch-36-s3f.ps1') -WorkingDirectory $root -RedirectStandardOutput (Join-Path $log 'diag-launch-out.txt') -RedirectStandardError (Join-Path $log 'diag-launch-err.txt') -PassThru -WindowStyle Hidden
Write-Host ('launcher pid=' + $lp.Id)
$client = $null
for ($i = 0; $i -lt 60 -and $null -eq $client; $i++) {
    try {
        $c = New-Object Net.Sockets.TcpClient
        $c.Connect('127.0.0.1', 7002)
        $client = $c
    } catch { Start-Sleep -Milliseconds 500 }
}
if ($null -eq $client) { Write-Host 'SERIAL CONNECT FAIL'; exit 3 }
$stream = $client.GetStream()
$stream.ReadTimeout = 500
$serFile = Join-Path $log 'serial-diag.txt'
$buf = New-Object IO.StreamWriter($serFile, $false)
$buf.AutoFlush = $true
$bytes = New-Object byte[] 4096
$t0 = Get-Date
$lastWrite = Get-Date
while (((Get-Date) - $t0).TotalSeconds -lt $Sec) {
    $q = @(Get-Process -Name 'qemu-system-aarch64' -ErrorAction SilentlyContinue)
    if ($q.Count -eq 0) { Write-Host 'QEMU exited'; break }
    try {
        $n = $stream.Read($bytes, 0, 4096)
        if ($n -gt 0) {
            $buf.Write([Text.Encoding]::UTF8.GetString($bytes, 0, $n))
            $lastWrite = Get-Date
        }
    } catch {}
    if (((Get-Date) - $lastWrite).TotalSeconds -ge 20) {
        try { $stream.WriteByte(13); $stream.WriteByte(10) } catch {}
        $lastWrite = Get-Date
    }
}
try { $buf.Close() } catch {}
Write-Host '--- serial tail ---'
Get-Content $serFile -Tail 60 -ErrorAction SilentlyContinue
Write-Host '--- qmp quit ---'
try {
    $tc = New-Object Net.Sockets.TcpClient; $tc.Connect('127.0.0.1', 14466)
    $st = $tc.GetStream(); $rd = New-Object IO.StreamReader($st); $wr = New-Object IO.StreamWriter($st); $wr.AutoFlush = $true
    [void]$rd.ReadLine(); $wr.WriteLine('{"execute":"qmp_capabilities"}'); Start-Sleep -Milliseconds 500; [void]$rd.ReadLine()
    $wr.WriteLine('{"execute":"quit"}'); Start-Sleep -Seconds 3; $tc.Close()
} catch { Write-Host ('qmp err: ' + $_.Exception.Message) }
Start-Sleep -Seconds 4
$q = @(Get-Process -Name 'qemu-system-aarch64' -ErrorAction SilentlyContinue)
if ($q.Count -gt 0) { $q | Stop-Process -Force; Write-Host 'force-killed' }
Write-Host 'DIAG-DONE'
