<#
.SYNOPSIS
    NoExcuse-SR Local Setup & Game Installer (RDNA 2 RX 6000 & RDNA 3 RX 7000).
    Auto-detects RDNA 2 vs RDNA 3, compiles all 192 RDNA 4 FP8-derived INT8 shaders locally
    from your own official AMD FSR 4.1.2.4555 amd_fidelityfx_upscaler_dx12.dll, and installs the proxy DLL.
#>
param(
    [string]$GameDir = "",
    [string]$OfficialDll = "",
    [string]$DxcPath = "",
    [switch]$Rdna2,
    [switch]$Uninstall
)

$ErrorActionPreference = "Stop"
$ScriptDir = $PSScriptRoot
$LocalCache = Join-Path $env:LOCALAPPDATA "FSR412_RDNA3_Opt"
New-Item -ItemType Directory -Force -Path $LocalCache | Out-Null

Write-Host "=====================================================================" -ForegroundColor Cyan
Write-Host "  NoExcuse-SR v1.1.0 — RDNA 2 & RDNA 3 Local Setup & Installer" -ForegroundColor Cyan
Write-Host "=====================================================================" -ForegroundColor Cyan

if ($GameDir -eq "") {
    $GameDir = Read-Host "Enter full path to game folder containing amd_fidelityfx_upscaler_dx12.dll (e.g. D:\Cyberpunk2077\bin\x64)"
}
$GameDir = $GameDir.Trim('"')
if (!(Test-Path $GameDir)) { throw "Game directory not found: $GameDir" }

$targetDll = Join-Path $GameDir "amd_fidelityfx_upscaler_dx12.dll"
$origDll   = Join-Path $GameDir "amd_fidelityfx_upscaler_dx12_orig.dll"
$targetBin = Join-Path $GameDir "fsr412_rdna3_opt.bin"

if ($Uninstall) {
    if (Test-Path $origDll) {
        Move-Item $origDll $targetDll -Force
        Write-Host "[OK] Restored original amd_fidelityfx_upscaler_dx12.dll." -ForegroundColor Green
    }
    if (Test-Path $targetBin) { Remove-Item $targetBin -Force }
    Write-Host "[OK] Uninstalled NoExcuse-SR from $GameDir." -ForegroundColor Green
    exit 0
}

# Locate official FSR 4.1.2.4555 DLL
if ($OfficialDll -eq "") {
    if (Test-Path $origDll) { $OfficialDll = $origDll }
    elseif (Test-Path $targetDll) { $OfficialDll = $targetDll }
    else { $OfficialDll = (Read-Host "Enter path to official AMD amd_fidelityfx_upscaler_dx12.dll (4.1.2.4555)").Trim('"') }
}
if (!(Test-Path $OfficialDll)) { throw "Official DLL not found: $OfficialDll" }

$ver = (Get-Item $OfficialDll).VersionInfo.FileVersion
Write-Host "Source official DLL: $OfficialDll (FileVersion=$ver)" -ForegroundColor Gray
if ($ver -notlike "4.1.2*") {
    Write-Host "[WARN] Expected AMD FSR 4.1.2.4555 DLL. If your game ships 4.1.1, pass -OfficialDll <path\to\4.1.2.4555\amd_fidelityfx_upscaler_dx12.dll>." -ForegroundColor Yellow
}

# Ensure DXC is available (auto-download Microsoft open-source DXC if missing)
if ($DxcPath -eq "") {
    $dxcCmd = Get-Command dxc.exe -ErrorAction SilentlyContinue
    if ($dxcCmd) { $DxcPath = $dxcCmd.Source }
    elseif (Test-Path "$LocalCache\dxc\bin\x64\dxc.exe") { $DxcPath = "$LocalCache\dxc\bin\x64\dxc.exe" }
    else {
        Write-Host "[DOWNLOADING] Microsoft DirectX Shader Compiler (DXC)..." -ForegroundColor Cyan
        $dxcZip = Join-Path $LocalCache "dxc.zip"
        Invoke-WebRequest -Uri "https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.8.2502/dxc_2025_02_20.zip" -OutFile $dxcZip -UseBasicParsing
        Expand-Archive -Path $dxcZip -DestinationPath "$LocalCache\dxc" -Force
        Remove-Item $dxcZip -Force -ErrorAction SilentlyContinue
        $DxcPath = "$LocalCache\dxc\bin\x64\dxc.exe"
    }
}
if (!(Test-Path $DxcPath)) { throw "dxc.exe not found: $DxcPath" }

# Compile local 192-shader cache if not already cached (separate filename if -Rdna2 forced)
$cacheTag  = if ($Rdna2) { "fsr412_opt_v110_rdna2.bin" } else { "fsr412_opt_v110.bin" }
$cachedBin = Join-Path $LocalCache $cacheTag
if (!(Test-Path $cachedBin)) {
    Write-Host "`n[1/2] Compiling 192 optimized shaders locally (~60s, one-time; auto-detecting RDNA 2 / RDNA 3)..." -ForegroundColor Cyan
    $txArgs = @($OfficialDll, $cachedBin, "--dxc", $DxcPath, "--shaders", "$ScriptDir\shaders")
    if ($Rdna2) { $txArgs += "--rdna2" }
    & "$ScriptDir\fsr412_transpiler.exe" @txArgs
    if ($LASTEXITCODE -ne 0) { throw "Local shader transpilation failed." }
} else {
    Write-Host "[1/2] Reusing locally compiled shader cache: $cachedBin" -ForegroundColor Green
}

Write-Host "[2/2] Installing NoExcuse-SR into $GameDir..." -ForegroundColor Cyan
if ((Test-Path $targetDll) -and !(Test-Path $origDll)) {
    Copy-Item $targetDll (Join-Path $GameDir "amd_fidelityfx_upscaler_dx12.dll.bak") -Force
}
Copy-Item $OfficialDll $origDll -Force
Copy-Item (Join-Path $ScriptDir "amd_fidelityfx_upscaler_dx12.dll") $targetDll -Force
Copy-Item $cachedBin $targetBin -Force

Write-Host "`n[SUCCESS] NoExcuse-SR installed in $GameDir!" -ForegroundColor Green
Write-Host "  Check log after launching game: $LocalCache\fsr412_rdna3_opt.log" -ForegroundColor Gray
