# TK-0: build kernel-ranchu-ksu via WSL Ubuntu (see scripts\build-ksu-kernel.sh).
# Usage: pwsh -NoProfile -File .\build-ksu-kernel.ps1 [-Distro Ubuntu]
param([string]$Distro = 'Ubuntu')
$ErrorActionPreference = 'Stop'
$sh = '/mnt/f/WorkBuddy/WSArebuild/output/p0/branches/ksu-common/scripts/build-ksu-kernel.sh'
Write-Host "==> kernel build in WSL distro $Distro (log: ~/tk0build/build.log)"
& wsl -d $Distro -- bash $sh
if ($LASTEXITCODE -ne 0) { throw "build-ksu-kernel failed rc=$LASTEXITCODE (see ~/tk0build/build.log)" }
Write-Host '==> done: output\p0\branches\ksu-common\kernel-ranchu-ksu'
