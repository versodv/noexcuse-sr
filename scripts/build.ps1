# NoExcuse-SR: Portable build script (MinGW-w64 g++)
# Builds transpiler, lock-free proxy DLL, and optional single-DLL packer into dist\.
param(
    [string]$MingwBin = "",
    [string]$OfficialDll = "",
    [string]$DxcPath = "",
    [switch]$PackSingleDll
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
Set-Location $root

if ($MingwBin -ne "") { $env:PATH = "$MingwBin;$env:PATH" }

$distDir = Join-Path $root "dist"
New-Item -ItemType Directory -Force -Path "$distDir\shaders" | Out-Null

function CheckExit($step) {
    if ($LASTEXITCODE -ne 0) { throw "$step failed with exit code $LASTEXITCODE" }
}

Write-Host "=== [1/3] Building fsr412_transpiler.exe ==="
g++ -std=c++17 -O2 -s -static -static-libgcc -static-libstdc++ `
    -Ithird_party\ffx_sdk -Isrc `
    src\fsr412_transpiler.cpp `
    -ld3d12 -ldxgi -o dist\fsr412_transpiler.exe
CheckExit "Build transpiler"

Write-Host "=== [2/3] Building unified proxy amd_fidelityfx_upscaler_dx12.dll (FSR4+ / FSR4- + Post-DWM Overlay) ==="
g++ -std=c++17 -O2 -s -shared -static -static-libgcc -static-libstdc++ `
    -Ithird_party\ffx_sdk -Isrc `
    src\proxy_dll.cpp src\proxy_dll.def `
    -ld3d12 -lgdi32 -o dist\amd_fidelityfx_upscaler_dx12.dll
CheckExit "Build proxy DLL"

Write-Host "=== [3/3] Building pack_single_dll.exe ==="
g++ -std=c++17 -O2 -s -municode -static -static-libgcc -static-libstdc++ `
    src\pack_single_dll.cpp `
    -o dist\pack_single_dll.exe
CheckExit "Build packer"

Copy-Item "shaders\prepass_opt.hlsl" "$distDir\shaders\prepass_opt.hlsl" -Force
Copy-Item "scripts\install_game.ps1","scripts\install_game.bat" "$distDir\" -Force

if ($OfficialDll -ne "") {
    if (!(Test-Path $OfficialDll)) { throw "Official DLL not found: $OfficialDll" }
    Write-Host "`n=== Running local 384-shader NoExcuse-SR transpiler (FSR4+ & Half-Width 12P FSR4-) ==="
    $argsList = @($OfficialDll, "$distDir\fsr412_rdna3_opt.bin", "--turbo", "--shaders", "$distDir\shaders")
    if ($DxcPath -ne "") { $argsList += @("--dxc", $DxcPath) }
    & "$distDir\fsr412_transpiler.exe" @argsList
    CheckExit "Run transpiler"

    if ($PackSingleDll) {
        New-Item -ItemType Directory -Force -Path "$root\personal_dll" | Out-Null
        & "$distDir\pack_single_dll.exe" `
            "$distDir\amd_fidelityfx_upscaler_dx12.dll" `
            "$OfficialDll" `
            "$distDir\fsr412_rdna3_opt.bin" `
            "$root\personal_dll\amd_fidelityfx_upscaler_dx12.dll"
        CheckExit "Pack single DLL"
        Write-Host "`nREADY: personal_dll\amd_fidelityfx_upscaler_dx12.dll (personal local use only — do NOT redistribute!)"
    }
} else {
    Write-Host "`nBuild complete in dist\!"
}
