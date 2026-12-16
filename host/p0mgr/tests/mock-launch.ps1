<#
冷启脚本替身（mock 验收专用）：真实运行时 p0mgr 拉起 ..\api36\launch-36-s3f.ps1；
mock 验收里用本脚本记录“确实被 spawn 过”，随后由 mock 串口模拟 boot 过程。
#>
param([string]$Marker = "$WsarRoot\output\p0\p0mgr\bin\x64\mock-launch-invoked.txt")
$WsarRoot = if ($env:WSAREBUILD_ROOT) { $env:WSAREBUILD_ROOT.TrimEnd('\','/') } else { (Resolve-Path (Join-Path $PSScriptRoot '..\..\..\..')).Path.TrimEnd('\','/') }
$WsarFwd  = $WsarRoot -replace '\\','/'
$WsarWsl  = $env:WSAREBUILD_ROOT_WSL
if (-not $WsarWsl) { $WsarWsl = ($WsarFwd -replace '^([A-Za-z]):', '/mnt/$1').ToLower() }
$dir = Split-Path -Parent $Marker
if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
Set-Content -Path $Marker -Value ("launcher spawned at " + (Get-Date -Format o)) -Encoding UTF8
