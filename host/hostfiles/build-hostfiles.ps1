# Build P0 HostFiles APK (com.p0.hostfiles) using the repo-local tools:
#  - rro-tools\bt30\android-11 (aapt2/d8/apksigner/zipalign, build-tools 30)
#  - rro-tools\jdk8\jdk8u514-b01 (javac/keytool/jar)
#  - rro-tools\platform34\android-34\android.jar (compile classpath)
# Same toolchain as build-hostbrowser.ps1 / build-hostime.ps1; dex-only, arch neutral.
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$tools = Join-Path (Split-Path $root -Parent) 'rro-tools'
$bt = Join-Path $tools 'bt30\android-11'
$jdkbin = Join-Path $tools 'jdk8\jdk8u514-b01\bin'
$androidJar = Join-Path $tools 'platform34\android-34\android.jar'
$javac = Join-Path $jdkbin 'javac.exe'
$jarExe = Join-Path $jdkbin 'jar.exe'
$keytool = Join-Path $jdkbin 'keytool.exe'
$aapt2 = Join-Path $bt 'aapt2.exe'
$d8 = Join-Path $bt 'd8.bat'
$zipalign = Join-Path $bt 'zipalign.exe'
foreach ($p in @($javac, $jarExe, $keytool, $aapt2, $d8, $zipalign, $androidJar)) {
    if (-not (Test-Path $p)) { throw "missing tool: $p" }
}
$env:JAVA_HOME = Split-Path $jdkbin -Parent
$classes = Join-Path $root 'classes'
$dexDir = Join-Path $root 'dex'
New-Item -ItemType Directory -Force -Path $classes, $dexDir | Out-Null
Get-ChildItem $classes -Recurse -File | Remove-Item -Force -ErrorAction SilentlyContinue
Get-ChildItem $dexDir -File | Remove-Item -Force -ErrorAction SilentlyContinue
$srcFiles = Get-ChildItem (Join-Path $root 'src\com\p0\hostfiles') -Filter '*.java' |
    ForEach-Object { $_.FullName }
& $javac -encoding UTF-8 -source 1.8 -target 1.8 -bootclasspath $androidJar -d $classes $srcFiles
if ($LASTEXITCODE -ne 0) { throw "javac failed $LASTEXITCODE" }
"javac-ok"
$classFiles = Get-ChildItem $classes -Recurse -Filter '*.class' | ForEach-Object { $_.FullName }
$d8jar = Join-Path $bt 'lib\d8.jar'
& java -jar $d8jar --lib $androidJar --min-api 26 --output $dexDir $classFiles
if ($LASTEXITCODE -ne 0) { throw "d8 failed $LASTEXITCODE" }
$dexFile = Join-Path $dexDir 'classes.dex'
if (-not (Test-Path $dexFile)) { throw "classes.dex not produced" }
"dex-ok"
$compiled = Join-Path $root 'compiled.zip'
$unsigned = Join-Path $root 'hostfiles-unsigned.apk'
& $aapt2 compile --dir (Join-Path $root 'res') -o $compiled
if ($LASTEXITCODE -ne 0) { throw "aapt2 compile failed $LASTEXITCODE" }
& $aapt2 link -o $unsigned --manifest (Join-Path $root 'AndroidManifest.xml') `
    -I $androidJar $compiled --min-sdk-version 26 --target-sdk-version 30 `
    --version-code 1 --version-name 1.0
if ($LASTEXITCODE -ne 0) { throw "aapt2 link failed $LASTEXITCODE" }
"aapt-ok"
Push-Location $dexDir
& $jarExe uf $unsigned classes.dex
if ($LASTEXITCODE -ne 0) { Pop-Location; throw "jar uf failed $LASTEXITCODE" }
Pop-Location
"dex-injected"
$aligned = Join-Path $root 'hostfiles-aligned.apk'
& $zipalign -f 4 $unsigned $aligned
if ($LASTEXITCODE -ne 0) { throw "zipalign failed $LASTEXITCODE" }
"align-ok"
$ks = Join-Path $root 'debug.keystore'
if (-not (Test-Path $ks)) {
    & $keytool -genkeypair -keystore $ks -storepass android -keypass android `
        -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 `
        -dname "CN=P0 HostFiles, O=P0, C=CN"
    if ($LASTEXITCODE -ne 0) { throw "keytool failed $LASTEXITCODE" }
    "keystore-created"
}
$java17 = Get-ChildItem (Join-Path $tools 'jre17') -Recurse -Filter 'java.exe' -ErrorAction SilentlyContinue |
    Select-Object -First 1 -ExpandProperty FullName
if (-not $java17) {
    throw "JRE17 not found under rro-tools\jre17"
}
$signerJar = Join-Path $bt 'lib\apksigner.jar'
$out = Join-Path $root 'hostfiles.apk'
& $java17 -jar $signerJar sign --ks $ks --ks-pass pass:android --key-pass pass:android --out $out $aligned
if ($LASTEXITCODE -ne 0) { throw "apksigner failed $LASTEXITCODE" }
& $java17 -jar $signerJar verify --verbose $out
if ($LASTEXITCODE -ne 0) { throw "verify failed $LASTEXITCODE" }
"BUILD-OK $out"