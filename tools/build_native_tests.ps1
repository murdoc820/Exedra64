# Compila la suite nativa del JIT y el escaner, y los sube al dispositivo (adb).
# Compiles the native JIT suite and the scanner, and pushes them to the device (adb).
# Uso / Usage: .\tools\build_native_tests.ps1 [-Only oryon_test|jit_scan|jit_diff] [-Device <serial>]
# Variables opcionales / Optional variables: HP_ADB_DEVICE, ANDROID_HOME, ANDROID_SDK_ROOT
param([string]$Only = "", [string]$Device = $env:HP_ADB_DEVICE)
$ErrorActionPreference = "Continue"

$root = Split-Path -Parent $PSScriptRoot
$sdk = if ($env:ANDROID_HOME) { $env:ANDROID_HOME }
       elseif ($env:ANDROID_SDK_ROOT) { $env:ANDROID_SDK_ROOT }
       else { "$env:LOCALAPPDATA\Android\Sdk" }

$clangName = "aarch64-linux-android31-clang++.cmd"
$clangSub = "toolchains\llvm\prebuilt\windows-x86_64\bin\$clangName"
$preferred = "$sdk\ndk\28.2.13676358\$clangSub"
if (Test-Path $preferred) {
    $ndk = $preferred
} else {
    $found = Get-ChildItem -Path "$sdk\ndk\*\$clangSub" -ErrorAction SilentlyContinue |
        Sort-Object { $v = $_.FullName.Substring($sdk.Length).TrimStart('\').Split('\')[1]; try { [version]$v } catch { [version]"0.0" } } -Descending |
        Select-Object -First 1
    if (-not $found) { throw "No se encontro el NDK (clang++) en $sdk\ndk / NDK clang++ not found" }
    $ndk = $found.FullName
}

$src = "$root\app\src\main\cpp"
$tst = "$root\app\src\test\cpp"
$out = "$env:TEMP\hyperplay-native-tests"; New-Item -ItemType Directory -Force $out | Out-Null
$adb = "$sdk\platform-tools\adb.exe"
$adbArgs = @()
if ($Device) { $adbArgs = @("-s", $Device) }

$common = @("-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-static-libstdc++", "-I$src",
            "$src\cpu\OryonEmitterBackend.cpp", "$src\cpu\HyperAotCache.cpp", "$src\cpu\GuestProfiler.cpp",
            "$src\loader\PeHeaderInspector.cpp", "-llog")
$targets = @{ "oryon_test" = "$tst\OryonEmitterBackendTest.cpp"; "jit_scan" = "$tst\JitScan.cpp"; "jit_diff" = "$tst\JitDiff.cpp" }
foreach ($name in $targets.Keys) {
    if ($Only -and $Only -ne $name) { continue }
    & $ndk @($targets[$name]) @common -o "$out\$name"
    if ($LASTEXITCODE -ne 0) { throw "fallo $name" }
    & $adb @adbArgs push "$out\$name" "/data/local/tmp/$name" | Out-Null
    & $adb @adbArgs shell chmod 755 "/data/local/tmp/$name"
    "$name OK"
}
