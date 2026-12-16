# GSI validation boot (run ON ARM, foreground SSH ok). Boots R158 GSI stack
# headless via api36\launch-36-s3f.ps1, drains serial 7002 (own client),
# waits for sys.boot_completed=1 in serial, then via serial shell: su checks,
# guest-wifi-enable.sh, hostime IME steps; via adb: installs + prop checks;
# finally guest poweroff. Prints VERDICT line. Pure ASCII (PS 5.1 safe).
param([int]$TimeoutSec = 420)
$ErrorActionPreference = 'Continue'
$root = Split-Path -Parent $PSScriptRoot
$log = Join-Path $root 'log'
New-Item -ItemType Directory -Force -Path $log | Out-Null
$env:P0_GFX_NO_WIN = '1'
Write-Host '=== R158 GSI validation boot (headless, serial-driven) ==='
$lp = Start-Process powershell -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $root 'api36\launch-36-s3f.ps1') -WorkingDirectory $root -RedirectStandardOutput (Join-Path $log 'gvalidate-launch-out.txt') -RedirectStandardError (Join-Path $log 'gvalidate-launch-err.txt') -PassThru -WindowStyle Hidden
Write-Host ('launcher pid=' + $lp.Id)
$client = $null
for ($i = 0; $i -lt 60 -and $null -eq $client; $i++) {
    try { $c = New-Object Net.Sockets.TcpClient; $c.Connect('127.0.0.1', 7002); $client = $c } catch { Start-Sleep -Milliseconds 500 }
}
if ($null -eq $client) { Write-Host 'VERDICT=FAIL serial connect failed'; exit 3 }
$stream = $client.GetStream()
$stream.ReadTimeout = 500
$serFile = Join-Path $log 'serial-validate-gsi.txt'
$sw = New-Object IO.StreamWriter($serFile, $false)
$sw.AutoFlush = $true
$buf = New-Object Text.StringBuilder
$bytes = New-Object byte[] 8192
function Drain([int]$Ms) {
    $t0 = Get-Date
    while (((Get-Date) - $t0).TotalMilliseconds -lt $Ms) {
        try {
            $n = $stream.Read($bytes, 0, 8192)
            if ($n -gt 0) {
                $s = [Text.Encoding]::UTF8.GetString($bytes, 0, $n)
                [void]$buf.Append($s)
                $sw.Write($s)
            }
        } catch {}
    }
}
function SendCmd([string]$Cmd, [int]$WaitSec = 30) {
    $mark = '__GV' + (Get-Random -Minimum 100000 -Maximum 999999) + '__'
    $startLen = $buf.Length
    $line = $Cmd + "`r`necho " + $mark + "`r`n"
    $lb = [Text.Encoding]::UTF8.GetBytes($line)
    $stream.Write($lb, 0, $lb.Length)
    $t0 = Get-Date
    $quiet = Get-Date
    $lastLen = -1
    while (((Get-Date) - $t0).TotalSeconds -lt $WaitSec) {
        Drain(400)
        $cur = $buf.ToString()
        if ($cur.Contains($mark)) {
            if ($cur.Length -eq $lastLen) {
                if (((Get-Date) - $quiet).TotalSeconds -ge 3) { break }
            } else { $quiet = Get-Date; $lastLen = $cur.Length }
        }
        if (((Get-Date) - $t0).TotalSeconds -ge 8 -and $cur.Length -eq $lastLen -and $cur.Contains($mark)) { break }
    }
    $all = $buf.ToString().Substring($startLen)
    $lines = @($all -split "`r?`n" | Where-Object { $_ -notmatch [regex]::Escape($mark) -and $_ -notmatch '^\s*[\d.]+\]\[' -and $_ -notmatch 'console:/' -and $_.Trim() -ne $Cmd })
    $txt = ($lines -join "`n").Trim()
    Write-Host ('$ ' + $Cmd)
    if ($txt) { Write-Host $txt }
    return $txt
}
$t0 = Get-Date
$bootOk = $false
while (((Get-Date) - $t0).TotalSeconds -lt $TimeoutSec) {
    Drain(2000)
    if ($buf.ToString() -match 'sys\.boot_completed=1') { $bootOk = $true; break }
    $q = @(Get-Process -Name 'qemu-system-aarch64' -ErrorAction SilentlyContinue)
    if ($q.Count -eq 0) { Write-Host 'QEMU exited early'; break }
}
$drainTail = $buf.ToString()
Write-Host ('boot marker sys.boot_completed=1 seen: ' + $bootOk + ' at ' + [int]((Get-Date) - $t0).TotalSeconds + 's')
$suOk = $false; $ksuVerOk = $false; $lockOk = $false; $hostimeOk = $false
$adb = Join-Path $root 'bin\adb.exe'
if ($bootOk) {
    try { $stream.WriteByte(13); $stream.WriteByte(10) } catch {}
    Drain(1500)
    $o = SendCmd 'su -V' 20
    if ($o -match '32767') { $ksuVerOk = $true }
    $o = SendCmd 'su 0 id' 20
    if ($o -match 'uid=0') { $suOk = $true }
    $o = SendCmd 'su 0 /data/adb/ksud debug version' 20
    Write-Host ('ksud debug version (above)')
    # adb-side installs (no root needed on user build for install)
    try {
        foreach ($portTry in @(15555, 5561)) { & $adb connect ("127.0.0.1:" + $portTry) 2>&1 | Out-Null }
        Start-Sleep -Seconds 2
        $devLines = (& $adb devices 2>&1 | Out-String)
        if ($devLines -match '127\.0\.0\.1:15555\s+device') { $adbS = '127.0.0.1:15555' }
        elseif ($devLines -match '127\.0\.0\.1:5561\s+device') { $adbS = '127.0.0.1:5561' }
        Write-Host ('adb target: ' + $adbS)
        Write-Host ($devLines)
        Write-Host ('adb boot_completed prop: ' + (& $adb -s $adbS shell getprop sys.boot_completed 2>&1 | Out-String).Trim())
        $hk = Join-Path $root 'tools\hostime.apk'
        $inst = (& $adb -s $adbS install -r $hk 2>&1 | Out-String).Trim()
        Write-Host ('hostime adb install: ' + $inst)
        $km = Join-Path $root 'tools\KernelSU.apk'
        if (Test-Path $km) {
            $inst2 = (& $adb -s $adbS install -r $km 2>&1 | Out-String).Trim()
            Write-Host ('KernelSU.apk adb install: ' + $inst2)
            Write-Host ('kernelsu pkg: ' + (& $adb -s $adbS shell pm path me.weishu.kernelsu 2>&1 | Out-String).Trim())
        }
        $gw = Join-Path $root 'tools\guest-wifi-enable.sh'
        if (Test-Path $gw) { & $adb -s $adbS push $gw /data/local/tmp/guest-wifi-enable.sh 2>&1 | Out-Null }
    } catch { Write-Host ('adb setup err: ' + $_.Exception.Message) }
    $o = SendCmd 'su 0 sh /data/local/tmp/guest-wifi-enable.sh' 60
    $o = SendCmd 'cmd lock_settings get-disabled --user 0' 20
    if ($o -match 'true') { $lockOk = $true }
    SendCmd 'settings put system peak_refresh_rate 120' 15 | Out-Null
    SendCmd 'settings put system min_refresh_rate 120' 15 | Out-Null
    SendCmd 'settings put global bluetooth_on 0' 15 | Out-Null
    SendCmd 'ime enable com.p0.hostime/.P0HostIme' 20 | Out-Null
    SendCmd 'ime set com.p0.hostime/.P0HostIme' 20 | Out-Null
    $o = SendCmd 'settings get secure default_input_method' 20
    if ($o -match 'com\.p0\.hostime') { $hostimeOk = $true }
    SendCmd 'su 0 cmd deviceidle whitelist +com.p0.hostime' 20 | Out-Null
    SendCmd 'su 0 am startservice -n com.p0.hostime/.P0CatalogService' 20 | Out-Null
    $o = SendCmd 'service list' 30
    Write-Host ('uwb in service list (serial): ' + [bool]($o -match 'uwb'))
    $o = SendCmd 'dumpsys uwb' 20
    SendCmd 'sync' 15 | Out-Null
}
try { $sw.Close() } catch {}
# graceful guest poweroff via serial su, then wait
try {
    $lb = [Text.Encoding]::UTF8.GetBytes("su 0 reboot -p`r`n")
    $stream.Write($lb, 0, $lb.Length)
    Write-Host 'guest reboot -p sent via serial'
} catch {}
$t1 = Get-Date
while (((Get-Date) - $t1).TotalSeconds -lt 90) {
    $q = @(Get-Process -Name 'qemu-system-aarch64' -ErrorAction SilentlyContinue)
    if ($q.Count -eq 0) { break }
    Start-Sleep -Seconds 3
}
$q = @(Get-Process -Name 'qemu-system-aarch64' -ErrorAction SilentlyContinue)
if ($q.Count -gt 0) {
    Write-Host 'guest poweroff did not exit in 90s; QMP quit fallback'
    try {
        $tc = New-Object Net.Sockets.TcpClient; $tc.Connect('127.0.0.1', 14466)
        $st = $tc.GetStream(); $rd = New-Object IO.StreamReader($st); $wr = New-Object IO.StreamWriter($st); $wr.AutoFlush = $true
        [void]$rd.ReadLine(); $wr.WriteLine('{"execute":"qmp_capabilities"}'); Start-Sleep -Milliseconds 500; [void]$rd.ReadLine()
        $wr.WriteLine('{"execute":"quit"}'); Start-Sleep -Seconds 3; $tc.Close()
    } catch { Write-Host ('qmp err: ' + $_.Exception.Message) }
    Start-Sleep -Seconds 5
    $q = @(Get-Process -Name 'qemu-system-aarch64' -ErrorAction SilentlyContinue)
    if ($q.Count -gt 0) { $q | Stop-Process -Force; Write-Host 'force-killed QEMU (fallback)' }
}
$pass = $bootOk -and $suOk -and $ksuVerOk -and $lockOk -and $hostimeOk
Write-Host ('checks: boot=' + $bootOk + ' su=' + $suOk + ' ksu32767=' + $ksuVerOk + ' lockDisabled=' + $lockOk + ' hostimeCurrent=' + $hostimeOk)
if ($pass) { Write-Host 'VERDICT=PASS' } else { Write-Host 'VERDICT=FAIL' }
Write-Host ('serial log: ' + $serFile)
