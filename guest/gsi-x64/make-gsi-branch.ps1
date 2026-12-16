# TK-2: build/refresh the GSI branch from a GSI zip + TK-0 public artifacts.
# Usage:
#   pwsh -NoProfile -File .\make-gsi-branch.ps1 [-GsiZip <path>] [-KeepUserdata]
# Inputs : GSI zip (system.img raw ext4 + vbmeta.img + build.prop),
#          TK-0 branch (kernel-ranchu-ksu by reference, vendor.img/initrd.img
#          copies, guest scripts, ksud, allowlist generator).
# Outputs: image\system.img (GSI), image\vendor.img (ksu-common copy + KSU
#          bootstrap init service patch), image\initrd.img (ksu-common copy),
#          run\s1\ud-gsi.raw (fresh seeded userdata unless -KeepUserdata),
#          launch.ps1/run.ps1 (generated from ksu-common templates, GSI ports:
#          serial 7202, monitor 15465, qmp 15476, hostfwd base 17555;
#          bluetooth 7001 unchanged per AGENTS.md freeze),
#          scripts\*.py guest tooling (ksu-common copies, port-adjusted).
# Swapping GSI version = rerun with a new -GsiZip (vendor/kernel follow the
# TK-0 branch; if the new GSI needs a different vendor API level, TK-0 must
# be re-evaluated - see TK-2 ticket).
param(
  [string]$GsiZip = '',
  [string]$KsuCommon = '',
  [switch]$KeepUserdata
)
$ErrorActionPreference = 'Stop'
$WsarRoot = if ($env:WSAREBUILD_ROOT) { $env:WSAREBUILD_ROOT.TrimEnd('\','/') } else { (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path.TrimEnd('\','/') }
$WsarFwd  = $WsarRoot -replace '\\','/'
$WsarWsl  = $env:WSAREBUILD_ROOT_WSL
if (-not $WsarWsl) { $WsarWsl = ($WsarFwd -replace '^([A-Za-z]):', '/mnt/$1').ToLower() }
if (-not $GsiZip) { $GsiZip = Join-Path $WsarRoot 'output\p0\branches\gsi-ksu\downloads\aosp_x86_64-exp-BP2A.250605.031.A3-13578795-47b1a5bc.zip' }
if (-not $KsuCommon) { $KsuCommon = Join-Path $WsarRoot 'output\p0\branches\ksu-common' }
$branch = Join-Path $WsarRoot 'output\p0\branches\gsi-ksu'
$img = Join-Path $branch 'image'
$expectedSha = '47b1a5bc29f31ffb451e9bb96cf30ce200498d5aa4258d75ec8b80a22adaf0e5'
function Step($m) { Write-Host "==> $m" }

Step "verify GSI zip sha256"
$h = (Get-FileHash $GsiZip -Algorithm SHA256).Hash.ToLower()
Write-Host "    sha256=$h"
if ($GsiZip -like '*BP2A.250605.031.A3*' -and $h -ne $expectedSha) { throw "GSI zip sha256 mismatch (expected $expectedSha)" }

Step "extract GSI system.img/build.prop/vbmeta.img -> image\"
python -c "import zipfile,sys; z=zipfile.ZipFile(sys.argv[1]); [z.extract(n,sys.argv[2]) for n in ('system.img','build.prop','vbmeta.img')]; print('extracted')" $GsiZip $img
if ($LASTEXITCODE -ne 0) { throw "GSI extract failed rc=$LASTEXITCODE" }

Step "check GSI build.prop (user/release-keys/debuggable=0/sdk36)"
$props = @{}
Get-Content (Join-Path $img 'build.prop') | ForEach-Object {
  if ($_ -match '^([^#=]+)=(.*)$') { $props[$matches[1].Trim()] = $matches[2].Trim() }
}
foreach ($k in @('ro.debuggable','ro.build.type','ro.build.tags','ro.secure','ro.adb.secure','ro.build.version.sdk')) {
  Write-Host "    $k=$($props[$k])"
}
if ($props['ro.debuggable'] -ne '0' -or $props['ro.build.type'] -ne 'user') { throw "GSI is not a user/debuggable=0 build - abort" }
if ($props['ro.build.version.sdk'] -ne '36') { Write-Host "    WARN: SDK != 36, vendor/kernel API match must be re-evaluated (TK-0)" }

Step "copy vendor/initrd from TK-0 branch (backup existing branch vendor first)"
$stamp = Get-Date -Format 'HHMM'
if (Test-Path (Join-Path $img 'vendor.img')) {
  $backupDir = Join-Path $WsarRoot 'output\p0\backup'
  if (-not (Test-Path -LiteralPath $backupDir)) { New-Item -ItemType Directory -Force -Path $backupDir | Out-Null }
  Copy-Item (Join-Path $img 'vendor.img') (Join-Path $backupDir "vendor.img-TK2-$stamp.bak") -Force
  Write-Host "    backed up old branch vendor -> output\p0\backup\vendor.img-TK2-$stamp.bak"
}
Remove-Item (Join-Path $img 'vendor.img') -Force -ErrorAction SilentlyContinue
Remove-Item (Join-Path $img 'initrd.img') -Force -ErrorAction SilentlyContinue
Copy-Item (Join-Path $KsuCommon 'image\vendor.img') (Join-Path $img 'vendor.img')
Copy-Item (Join-Path $KsuCommon 'image\initrd.img') (Join-Path $img 'initrd.img')
Copy-Item (Join-Path $WsarRoot 'output\p0\api36\fhci.py') (Join-Path $branch 'fhci.py') -Force
$p0mgrSrc = Join-Path $WsarRoot 'output\p0\p0mgr\bin\x64\p0mgr.exe'
if (Test-Path $p0mgrSrc) { Copy-Item $p0mgrSrc (Join-Path $branch 'p0mgr-bin\p0mgr.exe') -Force }
$dexSrc = Join-Path $WsarRoot 'output\p0\p0mgr\bin\x64\p0am.dex'
if (Test-Path $dexSrc) { Copy-Item $dexSrc (Join-Path $branch 'p0mgr-bin\p0am.dex') -Force }

Step "generate launch.ps1/run.ps1 from TK-0 templates (gsi-ksu paths, ports 7202/15465/15476, hostfwd 17555, ud-gsi.raw, TK-0 kernel by reference)"
$run = Get-Content (Join-Path $KsuCommon 'run.ps1') -Raw
$run = $run.Replace('branches\ksu-common','branches\gsi-ksu').Replace('branches/ksu-common','branches/gsi-ksu')
$run = $run.Replace('port=7102','port=7202').Replace('14465','15465').Replace('14476','15476').Replace('ud-ksu.raw','ud-gsi.raw')
$run = $run.Replace('printk.devkmsg=on','printk.devkmsg=on log_buf_len=4194304')  # TK-2: 4MiB kernel log ring (UWB spam rotation)
$oldKernel = '$kernelExe = if ($env:P0_KERNEL) { $env:P0_KERNEL } else { "$img/kernel-ranchu" }'
$newKernel = '$kernelExe = if ($env:P0_KERNEL) { $env:P0_KERNEL } else { "$WsarRoot\output\p0\branches\ksu-common\kernel-ranchu-ksu" }'
if (-not $run.Contains($oldKernel)) { throw "kernelExe line not found in TK-0 run.ps1 template" }
$run = $run.Replace($oldKernel, $newKernel)
$run = "# TK-2 GSI branch run.ps1 - GENERATED by make-gsi-branch.ps1 from ksu-common\run.ps1 (do not hand-edit; rerun make script).`r`n# Ports: serial 7202, monitor 15465, qmp 15476, hostfwd 17555, bluetooth 7001 (frozen). Kernel: TK-0 kernel-ranchu-ksu by reference.`r`n" + $run
Set-Content (Join-Path $branch 'run.ps1') $run -Encoding UTF8 -NoNewline

$launch = Get-Content (Join-Path $KsuCommon 'launch.ps1') -Raw
$launch = $launch.Replace('branches\ksu-common','branches\gsi-ksu').Replace('16555','17555')
$launch = "# TK-2 GSI branch launch - GENERATED by make-gsi-branch.ps1 from ksu-common\launch.ps1 (do not hand-edit; rerun make script).`r`n" + $launch
Set-Content (Join-Path $branch 'launch.ps1') $launch -Encoding UTF8 -NoNewline

Step "copy guest tooling scripts from TK-0 (port 7102->7202, guest_pull su-rm dropped, distinct pull ports)"
$guestScripts = @('ksu-selfcheck.py','deploy-hostime.py','install-manager.py','guest_pull.py','guest_push.py','serial_exec.py','serial_upload.py','wifi-prep.ps1','gen-allowlist.py')
foreach ($s in $guestScripts) {
  $src = Join-Path $KsuCommon "scripts\$s"
  if (-not (Test-Path $src)) { throw "missing TK-0 guest script $src" }
  $c = Get-Content $src -Raw
  $c = $c.Replace('7102','7202')
  if ($s -eq 'guest_pull.py') { $c = $c.Replace('su 0 rm -f','rm -f') }
  if ($s -eq 'ksu-selfcheck.py') { $c = $c.Replace('range(3)','range(6)') }  # serial spam tolerance on GSI
  if ($s -eq 'install-manager.py') { $c = $c.Replace('os.path.join(BRANCH, "downloads", "KernelSU_v3.3.2_32767-release.apk")', 'os.environ.get("KERNELSU_APK", "output/p0/branches/ksu-common/downloads/KernelSU_v3.3.2_32767-release.apk")') }  # manager APK is a TK-0 public artifact
  if ($s -eq 'wifi-prep.ps1') { $c = $c.Replace('branches\ksu-common\log','branches\gsi-ksu\log') }
  if ($s -eq 'deploy-hostime.py') {
    $c = $c.Replace("        while time.time() - quiet_since < 3.0:", "        drain_deadline = time.time() + 25.0  # TK-2: bound total drain (GSI UWB spam never goes quiet)`n        while time.time() - quiet_since < 3.0 and time.time() < drain_deadline:")
    $anchor = "    s.close()`n    ok = `"com.p0.hostime/.P0HostIme`" in out"
    $steps = "    run(`"am start -n com.p0.hostime/.TestActivity </dev/null >/dev/null 2>&1; echo TESTACTDONE`")`n    run(`"su 0 cmd deviceidle whitelist +com.p0.hostime </dev/null 2>&1; echo WLHOSTIME`")`n    run(`"su 0 am startservice -n com.p0.hostime/.P0CatalogService </dev/null 2>&1; echo CATSVCDONE`")`n"
    $c = $c.Replace($anchor, $steps + $anchor)
  }
  if ($s -eq 'deploy-hostime.py') { $c = $c.Replace('18082','18083') }
  if ($s -eq 'install-manager.py') { $c = $c.Replace('18081','18084') }
  Set-Content (Join-Path $branch "scripts\$s") $c -Encoding UTF8 -NoNewline
}
python (Join-Path $branch 'scripts\gen-allowlist.py') (Join-Path $branch '.allowlist')
if ($LASTEXITCODE -ne 0) { throw "allowlist generation failed" }

Step "run dir templates (cache qcow2 copy if missing, encryptionkey fresh unless KeepUserdata, pstore zeros if missing)"
$runDir = Join-Path $branch 'run\s1'
New-Item -ItemType Directory -Force $runDir | Out-Null
if (-not (Test-Path (Join-Path $runDir 'cache.img.qcow2'))) {
  # qcow2 has a relative backing file (cache.img raw) - copy both or QEMU fails to open it.
  Copy-Item (Join-Path $KsuCommon 'run\s1\cache.img') (Join-Path $runDir 'cache.img')
  Copy-Item (Join-Path $KsuCommon 'run\s1\cache.img.qcow2') (Join-Path $runDir 'cache.img.qcow2')
}
if (-not $KeepUserdata -or -not (Test-Path (Join-Path $runDir 'encryptionkey.img'))) {
  Copy-Item (Join-Path $WsarRoot 'output\p0\api36\sdk\system-images\android-36\default\x86_64\encryptionkey.img') (Join-Path $runDir 'encryptionkey.img') -Force
}
if (-not (Test-Path (Join-Path $runDir 'pstore.bin'))) {
  python -c "import sys; open(sys.argv[1],'wb').write(b'\x00'*65536)" (Join-Path $runDir 'pstore.bin')
}

Step "patch branch initrd fstab for plain GSI system (PCI-direct system, no super/logical/avb) via WSL"
& wsl -d Ubuntu -- bash "$WsarWsl/output/p0/branches/gsi-ksu/scripts/patch-gsi-initrd.sh"
if ($LASTEXITCODE -ne 0) { throw "initrd patch failed rc=$LASTEXITCODE" }

Step "patch branch vendor (KSU bootstrap init service) via WSL"
& wsl -d Ubuntu -- bash "$WsarWsl/output/p0/branches/gsi-ksu/scripts/patch-gsi-vendor.sh"
if ($LASTEXITCODE -ne 0) { throw "vendor patch failed rc=$LASTEXITCODE" }

if ($KeepUserdata) {
  Step "keep existing userdata (skip seeding)"
} else {
  Step "create fresh seeded userdata via WSL"
  & wsl -d Ubuntu -- bash "$WsarWsl/output/p0/branches/gsi-ksu/scripts/make-gsi-userdata.sh"
  if ($LASTEXITCODE -ne 0) { throw "userdata seeding failed rc=$LASTEXITCODE" }
}

Step "summary (hashes)"
foreach ($f in @('image\system.img','image\vendor.img','image\initrd.img')) {
  $p = Join-Path $branch $f
  $hh = (Get-FileHash $p -Algorithm SHA256).Hash.ToLower()
  Write-Host "    $f $((Get-Item $p).Length)B sha256=$hh"
}
Write-Host "MAKE-GSI-DONE (kernel by reference: $KsuCommon\kernel-ranchu-ksu)"
