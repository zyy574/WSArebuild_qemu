# Build P0AM1 helper dex (shell-uid app_process resident, Scheme A):
# usage: app_process -Djava.class.path=/data/local/tmp/p0am.dex /system/bin com.p0.hostime.AmHelper
# Reuses repo-local rro-tools (same as hostime): javac8 + android-34 jar + d8.
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$tools = Join-Path (Split-Path $root -Parent) 'rro-tools'
$bt = Join-Path $tools 'bt30\android-11'
$jdkbin = Join-Path $tools 'jdk8\jdk8u514-b01\bin'
$androidJar = Join-Path $tools 'platform34\android-34\android.jar'
$javac = Join-Path $jdkbin 'javac.exe'
foreach ($p in @($javac, $androidJar)) {
    if (-not (Test-Path $p)) { throw "missing tool: $p" }
}
$env:JAVA_HOME = Split-Path $jdkbin -Parent

$classes = Join-Path $root 'classes'
$dexDir = Join-Path $root 'dex'
New-Item -ItemType Directory -Force -Path $classes, $dexDir | Out-Null
Get-ChildItem $classes -Recurse -File | Remove-Item -Force -ErrorAction SilentlyContinue

$srcFiles = Get-ChildItem (Join-Path $root 'src\com\p0\hostime') -Filter '*.java' |
    ForEach-Object { $_.FullName }
& $javac -source 1.8 -target 1.8 -bootclasspath $androidJar -d $classes $srcFiles
if ($LASTEXITCODE -ne 0) { throw "javac failed $LASTEXITCODE" }
"javac-ok"

$classFiles = Get-ChildItem $classes -Recurse -Filter '*.class' | ForEach-Object { $_.FullName }
$dexClasses = Join-Path $dexDir 'classes.dex'
if (Test-Path $dexClasses) { Remove-Item $dexClasses -Force }
$d8jar = Join-Path $bt 'lib\d8.jar'
& java -jar $d8jar --lib $androidJar --output $dexDir $classFiles
if ($LASTEXITCODE -ne 0) { throw "d8 failed $LASTEXITCODE" }
if (-not (Test-Path $dexClasses)) { throw "classes.dex not produced" }

$out = Join-Path $root 'p0am.dex'
Copy-Item $dexClasses $out -Force
$item = Get-Item $out
"BUILD-OK $out ($($item.Length) bytes)"
