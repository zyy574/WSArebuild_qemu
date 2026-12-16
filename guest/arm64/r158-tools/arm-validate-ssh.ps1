# SSH headless validation for R158 package (run ON the ARM machine).
# Boots via api36\launch-36-s3f.ps1 with P0_GFX_NO_WIN=1, waits for
# BOOT_COMPLETED + launcher Displayed in logcat, applies guest settings
# (bluetooth_on=0, peak/min=120), installs tools\hostime.apk, then guest
# poweroff (reboot -p) and waits for QEMU exit. Prints VERDICT line.
# Usage: powershell -ExecutionPolicy Bypass -File tools\arm-validate-ssh.ps1 [-TimeoutSec 420]
param([int]$TimeoutSec = 420)
$ErrorActionPreference = 'Continue'
$root = Split-Path -Parent $PSScriptRoot
$log = Join-Path $root 'log'
New-Item -ItemType Directory -Force -Path $log | Out-Null
$env:P0_GFX_NO_WIN = '1'
Write-Host '=== R158 SSH validation boot (headless) ==='
$lp = Start-Process powershell -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $root 'api36\launch-36-s3f.ps1') -WorkingDirectory $root -RedirectStandardOutput (Join-Path $log 'validate-launch-out.txt') -RedirectStandardError (Join-Path $log 'validate-launch-err.txt') -PassThru -WindowStyle Hidden
Write-Host ('launcher pid=' + $lp.Id)
$logcat = Join-Path $log 'guest-logcat.txt'
$gfxlog = Join-Path $log 'p0-gfx-host.txt'
$t0 = Get-Date
$bootAt = -1; $dispAt = -1
while (((Get-Date) - $t0).TotalSeconds -lt $TimeoutSec) {
    Start-Sleep -Seconds 5
    $q = @(Get-Process -Name 'qemu-system-aarch64' -ErrorAction SilentlyContinue)
    if ($q.Count -eq 0) { Write-Host 'QEMU exited early'; break }
    if ((Test-Path $logcat)) {
        # search last 8MB (logcat volume scrolls markers past a small tail)
        try {
            $fs = [IO.File]::Open($logcat, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
            $take = [Math]::Min([int64]$fs.Length, 8MB)
            [void]$fs.Seek(-$take, [IO.SeekOrigin]::End)
            $sr = New-Object IO.StreamReader($fs)
            $tail = $sr.ReadToEnd()
            $sr.Close()
        } catch { $tail = '' }
        if ($bootAt -lt 0 -and ($tail -match 'BOOT_COMPLETED_BROADCAST_COMPLETION_LATENCY_REPORTED')) { $bootAt = [int]((Get-Date) - $t0).TotalSeconds; Write-Host ('BOOT_COMPLETED marker at ' + $bootAt + 's') }
        if ($dispAt -lt 0 -and ($tail -match 'Displayed [^\r\n]*([Ll]auncher|nexuslauncher)')) { $dispAt = [int]((Get-Date) - $t0).TotalSeconds; Write-Host ('launcher Displayed at ' + $dispAt + 's') }
    }
    if ($bootAt -ge 0 -and $dispAt -ge 0) { break }
    if ($bootAt -ge 0 -and ((Get-Date) - $t0).TotalSeconds -gt ($bootAt + 45)) { break }
}
Write-Host ('markers: boot=' + $bootAt + 's displayed=' + $dispAt + 's')
if (Test-Path $gfxlog) {
    Write-Host '--- gfx host tail ---'
    Get-Content $gfxlog -Tail 15 -ErrorAction SilentlyContinue
}
$adb = Join-Path $root 'bin\adb.exe'
$ok = ($bootAt -ge 0)
if ($ok) {
    try {
        & $adb connect 127.0.0.1:5561 2>&1 | Out-Null
        Start-Sleep -Seconds 3
        Write-Host ('boot_completed prop: ' + (& $adb -s 127.0.0.1:5561 shell getprop sys.boot_completed 2>&1 | Out-String).Trim())
        & $adb -s 127.0.0.1:5561 shell settings put global bluetooth_on 0 2>&1 | Out-Null
        & $adb -s 127.0.0.1:5561 shell settings put system peak_refresh_rate 120 2>&1 | Out-Null
        & $adb -s 127.0.0.1:5561 shell settings put system min_refresh_rate 120 2>&1 | Out-Null
        Write-Host ('bluetooth_on=' + (& $adb -s 127.0.0.1:5561 shell settings get global bluetooth_on 2>&1 | Out-String).Trim())
        $apk = Join-Path $root 'tools\hostime.apk'
        if (Test-Path $apk) {
            $inst = (& $adb -s 127.0.0.1:5561 install -r $apk 2>&1 | Out-String).Trim()
            Write-Host ('hostime install (adb install -r): ' + $inst)
            if ($inst -notmatch 'Success') {
                & $adb -s 127.0.0.1:5561 push $apk /data/local/tmp/hostime.apk 2>&1 | Out-Null
                $inst2 = (& $adb -s 127.0.0.1:5561 shell pm install -r /data/local/tmp/hostime.apk 2>&1 | Out-String).Trim()
                Write-Host ('hostime install (pm fallback): ' + $inst2)
                $inst = $inst2
            }
            $inst | Set-Content (Join-Path $log 'hostime-install.txt') -Encoding UTF8
            Write-Host ('hostime pkg check: ' + (& $adb -s 127.0.0.1:5561 shell pm path com.p0.hostime 2>&1 | Out-String).Trim())
        }
        # KernelSU userspace install (TK-0 guest-install-ksu.sh method):
        # push ksud(aarch64)+allowlist+install script, run via AOSP su bootstrap.
        $ksud = Join-Path $root 'tools\ksud'
        $allow = Join-Path $root 'tools\.allowlist'
        $kinst = Join-Path $root 'tools\guest-install-ksu.sh'
        if ((Test-Path $ksud) -and (Test-Path $kinst)) {
            & $adb -s 127.0.0.1:5561 push $ksud /data/local/tmp/ksud 2>&1 | Out-Null
            if (Test-Path $allow) { & $adb -s 127.0.0.1:5561 push $allow /data/local/tmp/.allowlist 2>&1 | Out-Null }
            & $adb -s 127.0.0.1:5561 push $kinst /data/local/tmp/guest-install-ksu.sh 2>&1 | Out-Null
            $kin = (& $adb -s 127.0.0.1:5561 shell su 0 sh /data/local/tmp/guest-install-ksu.sh 2>&1 | Out-String)
            Write-Host ('ksu install tail: ' + (($kin -split "`n") | Select-Object -Last 3) -join ' | ')
            Write-Host ('su -V: ' + (& $adb -s 127.0.0.1:5561 shell su -V 2>&1 | Out-String).Trim())
            Write-Host ('su 0 id: ' + (& $adb -s 127.0.0.1:5561 shell su 0 id 2>&1 | Out-String).Trim())
            Write-Host ('ksud version: ' + (& $adb -s 127.0.0.1:5561 shell su 0 /data/adb/ksud debug version 2>&1 | Out-String).Trim())
        } else { Write-Host 'ksu tools missing, skipping KSU install' }
        # keyguard + uwb checks (vendor p0-keyguard service also applies these at boot_completed)
        & $adb -s 127.0.0.1:5561 shell cmd lock_settings set-disabled --user 0 true 2>&1 | Out-Null
        Write-Host ('lock_settings get-disabled: ' + (& $adb -s 127.0.0.1:5561 shell cmd lock_settings get-disabled --user 0 2>&1 | Out-String).Trim())
        $uwbSvc = (& $adb -s 127.0.0.1:5561 shell service list 2>&1 | Out-String)
        Write-Host ('uwb in service list: ' + [bool]($uwbSvc -match 'uwb'))
        $uwbDump = (& $adb -s 127.0.0.1:5561 shell dumpsys uwb 2>&1 | Out-String)
        Write-Host ('dumpsys uwb first line: ' + (($uwbDump -split "`n")[0]).Trim())
        & $adb -s 127.0.0.1:5561 shell sync 2>&1 | Out-Null
    } catch { Write-Host ('adb setup err: ' + $_.Exception.Message) }
}
# graceful guest poweroff, then wait
try {
    & $adb connect 127.0.0.1:5561 2>&1 | Out-Null
    Start-Sleep -Seconds 2
    & $adb -s 127.0.0.1:5561 root 2>&1 | Out-Null
    Start-Sleep -Seconds 2
    & $adb -s 127.0.0.1:5561 connect 127.0.0.1:5561 2>&1 | Out-Null
    & $adb -s 127.0.0.1:5561 shell reboot -p 2>&1 | Out-Null
    Write-Host 'guest reboot -p sent'
} catch { Write-Host ('poweroff adb err: ' + $_.Exception.Message) }
$t1 = Get-Date
while (((Get-Date) - $t1).TotalSeconds -lt 90) {
    $q = @(Get-Process -Name 'qemu-system-aarch64' -ErrorAction SilentlyContinue)
    if ($q.Count -eq 0) { break }
    Start-Sleep -Seconds 3
}
$q = @(Get-Process -Name 'qemu-system-aarch64' -ErrorAction SilentlyContinue)
if ($q.Count -gt 0) {
    Write-Host 'guest poweroff did not exit QEMU in 90s; QMP quit fallback'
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
if ($ok) { Write-Host 'VERDICT=PASS' } else { Write-Host 'VERDICT=FAIL' }
Write-Host ('details: bootAt=' + $bootAt + ' dispAt=' + $dispAt + ' logs=' + $log)
