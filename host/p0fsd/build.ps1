# 构建 p0fsd（guest 侧用户态 FUSE 守护进程，raw FUSE + 17007 RPC）
# 产物：p0fsd-x64（x86_64 静态 ELF）、p0fsd-arm64（aarch64 静态 ELF），并复制到 p0mgr\bin\{x64,arm64}\。
# 用法：pwsh -File build.ps1 [-Target all|x64|arm64]
param([string]$Target = 'all')
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$clang = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\Llvm\x64\bin\clang.exe'
$lld = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\Llvm\x64\bin\ld.lld.exe'
if (-not (Test-Path $clang)) {
    # 回退：PATH 里的 clang / ld.lld
    $clang = (Get-Command clang -ErrorAction Stop).Source
    $lld = (Get-Command ld.lld -ErrorAction Stop).Source
}
function Build-One([string]$tgt, [string]$out) {
    $obj = Join-Path $here ($out + '.o')
    $bin = Join-Path $here $out
    & $clang "--target=$tgt-linux-gnu" -Os -ffreestanding -fno-builtin -fno-stack-protector -nostdlib `
        -ffunction-sections -fdata-sections -c (Join-Path $here 'p0fsd.c') -o $obj
    if ($LASTEXITCODE -ne 0) { throw "compile failed ($tgt)" }
    & $lld -static --gc-sections --strip-all -e _start $obj -o $bin
    if ($LASTEXITCODE -ne 0) { throw "link failed ($tgt)" }
    $len = (Get-Item $bin).Length
    Write-Host ("  OK  {0} ({1} bytes)" -f $bin, $len)
}
if ($Target -eq 'all' -or $Target -eq 'x64') { Build-One 'x86_64' 'p0fsd-x64' }
if ($Target -eq 'all' -or $Target -eq 'arm64') { Build-One 'aarch64' 'p0fsd-arm64' }
# 复制到 p0mgr\bin（管理器 ResolveP0Fsd 的最近搜索路径）
$mgrBin = Join-Path $here '..\p0mgr\bin'
if ($Target -eq 'all' -or $Target -eq 'x64') {
    $d = Join-Path $mgrBin 'x64'; if (Test-Path $d) { Copy-Item (Join-Path $here 'p0fsd-x64') (Join-Path $d 'p0fsd-x64') -Force }
}
if ($Target -eq 'all' -or $Target -eq 'arm64') {
    $d = Join-Path $mgrBin 'arm64'; if (Test-Path $d) { Copy-Item (Join-Path $here 'p0fsd-arm64') (Join-Path $d 'p0fsd-arm64') -Force }
}