# NoExcuse-SR: Portable build script (MinGW-w64 g++ + windres)
# Builds transpiler, lock-free universal proxy DLL (Modular + Monolithic), and optional single-DLL packer into dist\.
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

$distDir  = Join-Path $root "dist"
$buildDir = Join-Path $root "build"
New-Item -ItemType Directory -Force -Path "$distDir\shaders" | Out-Null
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null

function CheckExit($step) {
    if ($LASTEXITCODE -ne 0) { throw "$step failed with exit code $LASTEXITCODE" }
}

Write-Host "=== [1/4] Building fsr412_transpiler.exe ==="
g++ -std=c++17 -O2 -s -static -static-libgcc -static-libstdc++ `
    -Ithird_party\ffx_sdk -Isrc `
    src\fsr412_transpiler.cpp `
    -ld3d12 -ldxgi -o dist\fsr412_transpiler.exe
CheckExit "Build transpiler"

Write-Host "=== [2/4] Compiling version.rc resource ==="
$verObj = Join-Path $buildDir "version_res.o"
windres src\version.rc -O coff -o $verObj
CheckExit "Compile version.rc"

Write-Host "=== [3/4] Building universal proxy amd_fidelityfx_upscaler_dx12.dll (Modular + Monolithic, FSR4+/FSR4-/FSR4- Lite) ==="
g++ -std=c++17 -O2 -s -shared -static -static-libgcc -static-libstdc++ `
    -Ithird_party\ffx_sdk -Isrc `
    src\proxy_dll.cpp src\proxy_dll.def $verObj `
    -ld3d12 -lgdi32 -o dist\amd_fidelityfx_upscaler_dx12.dll
CheckExit "Build proxy DLL"

Write-Host "=== [4/4] Building pack_single_dll.exe ==="
g++ -std=c++17 -O2 -s -municode -static -static-libgcc -static-libstdc++ `
    src\pack_single_dll.cpp `
    -o dist\pack_single_dll.exe
CheckExit "Build packer"

Copy-Item "shaders\prepass_opt.hlsl" "$distDir\shaders\prepass_opt.hlsl" -Force
Copy-Item "scripts\install_game.ps1","scripts\install_game.bat","scripts\uninstall_game.bat" "$distDir\" -Force

# Audit binary DLL imports (zero MinGW/pthread runtime dependencies)
$objdumpCmd = Get-Command objdump.exe -ErrorAction SilentlyContinue
if ($objdumpCmd) {
    Write-Host "`n=== Auditing binary DLL imports ==="
    foreach ($b in @("dist\amd_fidelityfx_upscaler_dx12.dll", "dist\fsr412_transpiler.exe", "dist\pack_single_dll.exe")) {
        $deps = (& $objdumpCmd.Source -p $b | Select-String "DLL Name:") -replace '^\s*DLL Name:\s*', '' | ForEach-Object { $_.Trim() }
        Write-Host ("  {0,-42} -> {1}" -f (Split-Path $b -Leaf), ($deps -join ", "))
        foreach ($d in $deps) {
            if ($d -match "(?i)winpthread|libstdc|libgcc|msys-|cygwin") {
                throw "Forbidden MinGW runtime DLL dependency in ${b}: $d"
            }
        }
    }
    Write-Host "[AUDIT PASS] All 3 binaries depend ONLY on standard Windows system DLLs." -ForegroundColor Green
}

if ($OfficialDll -ne "") {
    if (!(Test-Path $OfficialDll)) { throw "Official DLL not found: $OfficialDll" }
    Write-Host "`n=== Running local parallel NoExcuse-SR transpiler (FSR4+ / FSR4- / FSR4- Lite) ==="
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
