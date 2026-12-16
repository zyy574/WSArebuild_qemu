# Embed a PerMonitorV2 DPI manifest into qemu-system-x86_64.exe.
# The manifest must be present before process start; runtime API calls cannot
# replace it for DPI-aware window sizing.
param(
    [string]$Exe = $(if ($env:QEMU_EXE) { $env:QEMU_EXE } else { Join-Path (Get-Location) 'qemu-system-x86_64.exe' }),
    [string]$Manifest = '',
    [string]$Mt = $(if ($env:MT_EXE) { $env:MT_EXE } else { 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\mt.exe' })
)
if (-not $Manifest) { $Manifest = Join-Path (Split-Path -Parent $PSScriptRoot) 'build\qemu-dpi.manifest' }
if (-not (Test-Path -LiteralPath $Mt)) { throw "mt.exe not found: $Mt (set MT_EXE)" }
if (-not (Test-Path -LiteralPath $Manifest)) { throw "manifest not found: $Manifest" }
if (-not (Test-Path -LiteralPath $Exe)) { throw "exe not found: $Exe" }
& $Mt -manifest $Manifest -outputresource:"$Exe;#1"
if ($LASTEXITCODE -ne 0) { throw "mt failed: $LASTEXITCODE" }
Write-Host "dpi manifest embedded -> $Exe"