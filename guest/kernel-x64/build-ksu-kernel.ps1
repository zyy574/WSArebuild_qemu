# TK-0: build kernel-ranchu-ksu via WSL Ubuntu (see scripts\build-ksu-kernel.sh).
# Usage: pwsh -NoProfile -File .\build-ksu-kernel.ps1 [-Distro Ubuntu]
param([string]$Distro = 'Ubuntu')
$ErrorActionPreference = 'Stop'
$drive = $PSScriptRoot.Substring(0,1).ToLower()
$rest = $PSScriptRoot.Substring(2) -replace '\\','/'
$repoWsl = "/mnt/$drive$rest"
$sh = "$repoWsl/scripts/build-ksu-kernel.sh"
Write-Host "==> kernel build in WSL distro $Distro (log: ~/tk0build/build.log)"
& wsl -d $Distro -- bash $sh
if ($LASTEXITCODE -ne 0) { throw "build-ksu-kernel failed rc=$LASTEXITCODE (see ~/tk0build/build.log)" }
Write-Host '==> done: kernel-ranchu-ksu'
