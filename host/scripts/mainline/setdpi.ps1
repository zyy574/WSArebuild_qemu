# 给 qemu-system-x86_64.exe 嵌入 PerMonitorV2 DPI 清单（Windows 缩放的正确处理方式：
# 清单在进程启动前生效，之后任何 API 都不能再改，因此必须走清单，不能只靠
# SetProcessDpiAwarenessContext / SetThreadDpiAwarenessContext）。
param([string]$Exe = 'F:\WorkBuddy\WSArebuild\MSVC-PATH-TICKETS\work\T1\qemu-src-msvc\build\qemu-system-x86_64.exe')
$mt = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\mt.exe'
$man = 'F:\WorkBuddy\WSArebuild\MSVC-PATH-TICKETS\work\T1\qemu-dpi.manifest'
if (-not (Test-Path $mt)) { throw "mt.exe not found" }
if (-not (Test-Path $Exe)) { throw "exe not found: $Exe" }
& $mt -manifest $man -outputresource:"$Exe;#1"
if ($LASTEXITCODE -ne 0) { throw "mt failed: $LASTEXITCODE" }
Write-Host "dpi manifest embedded -> $Exe"
