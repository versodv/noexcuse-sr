<#
.SYNOPSIS
    Universal 1-Click Game Installer for NoExcuse-SR v2.2.2 (FSR4+, FSR4-, & FSR4- Lite for RDNA 3 & RDNA 2; Native FP8 Passthrough + RCAS on RDNA 4).

.DESCRIPTION
    Automatically locates (or downloads from official AMD FidelityFX SDK v2.4.0) the official AMD FSR 4.1.2.4555
    amd_fidelityfx_upscaler_dx12.dll, compiles all 528 unified shaders ONCE into %LOCALAPPDATA%\FSR412_RDNA3_Opt\,
    auto-discovers installed FSR games across Steam, Epic, Xbox/Game Pass, GOG, Ubisoft, EA, DODI, FitGirl & custom folders,
    and automatically adapts to the game's FidelityFX DLL layout:
      1) Modular Upscaler DLL (amd_fidelityfx_upscaler_dx12.dll — any version: 4.1.2, 4.1.1, 4.0.x, 3.1.x -> upgraded to FSR 4.1.2!)
      2) Single Monolithic DLL (amd_fidelityfx_dx12.dll — routes Upscaler 0x0001xxxx to FSR 4.1.2 FSR4+/FSR4-, forwards FG/other effects to .dll.old; fully compatible with NoExcuse-FG Zero-Touch!)
      3) FFX Loader only (amd_fidelityfx_loader_dx12.dll — places modular upscaler DLL alongside it)
#>
param(
    [string]$GameDir = "",
    [string]$OfficialDll = "",
    [string]$DxcPath = "",
    [switch]$Rdna2,
    [switch]$Uninstall,
    [switch]$NoGui,
    [switch]$ExactDir
)

$ErrorActionPreference = "Stop"
$ScriptDir  = $PSScriptRoot
$LocalCache = Join-Path $env:LOCALAPPDATA "FSR412_RDNA3_Opt"
$FgCache    = Join-Path $env:LOCALAPPDATA "RDNA3-MLFG"
$ShaderPackVer = "v2.2.0"
$CompatShaderPackVers = @("v2.2.0")

Write-Host "=====================================================================" -ForegroundColor Cyan
Write-Host "  NoExcuse-SR v2.2.2 — Universal FSR4+ / FSR4- / FSR4- Lite Installer" -ForegroundColor Cyan
Write-Host "=====================================================================" -ForegroundColor Cyan

# Check if user opened install_game.bat directly inside an unextracted Windows ZIP preview
if ($ScriptDir -match '(?i)\\Temp[0-9]*_' -or $ScriptDir -match '(?i)\\AppData\\Local\\Temp\\Temp') {
    Write-Host "[ERROR] ZIP archive has not been extracted! Extract all files to a folder first." -ForegroundColor Red
    if (!$NoGui -and [Environment]::UserInteractive) {
        try {
            Add-Type -AssemblyName System.Windows.Forms | Out-Null
            [System.Windows.Forms.MessageBox]::Show(
                "Please extract the downloaded ZIP archive to a folder first ('Extract All'), then run install_game.bat from the extracted folder.",
                "Extract ZIP First", "OK", "Error") | Out-Null
        } catch {}
    }
    exit 1
}

# Locate our built Universal Proxy DLL & transpiler (only needed for install/update)
$ProxyDll = ""
$TranspilerExe = ""
$ShadersDir = ""
if (!$Uninstall) {
    foreach ($c in @(
        (Join-Path $ScriptDir "amd_fidelityfx_upscaler_dx12.dll"),
        (Join-Path $ScriptDir "..\dist\amd_fidelityfx_upscaler_dx12.dll")
    )) {
        if (Test-Path $c) { $ProxyDll = (Resolve-Path $c).Path; break }
    }
    foreach ($c in @(
        (Join-Path $ScriptDir "fsr412_transpiler.exe"),
        (Join-Path $ScriptDir "..\dist\fsr412_transpiler.exe")
    )) {
        if (Test-Path $c) { $TranspilerExe = (Resolve-Path $c).Path; break }
    }
    foreach ($c in @(
        (Join-Path $ScriptDir "shaders"),
        (Join-Path $ScriptDir "..\dist\shaders"),
        (Join-Path $ScriptDir "..\shaders")
    )) {
        if (Test-Path (Join-Path $c "prepass_opt.hlsl")) { $ShadersDir = (Resolve-Path $c).Path; break }
    }
    if (!$ProxyDll) {
        Write-Host "[ERROR] Built proxy DLL 'amd_fidelityfx_upscaler_dx12.dll' not found next to install_game script!" -ForegroundColor Red
        exit 1
    }
}

$AmdSdkUrl    = "https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases/tag/v2.4.0"
$AmdSdkZipUrl = "https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/archive/refs/tags/v2.4.0.zip"

function Show-TopMessageBox([string]$Text, [string]$Title, [string]$Buttons = "OK", [string]$Icon = "Information") {
    if ($NoGui -or ![Environment]::UserInteractive) { return "Cancel" }
    try {
        Add-Type -AssemblyName System.Windows.Forms | Out-Null
        $top = New-Object System.Windows.Forms.Form
        $top.TopMost = $true
        $top.StartPosition = "Manual"
        $top.Location = New-Object System.Drawing.Point(-32000, -32000)
        $top.Size = New-Object System.Drawing.Size(1, 1)
        $top.ShowInTaskbar = $false
        $btnEnum  = [System.Windows.Forms.MessageBoxButtons]::$Buttons
        $iconEnum = [System.Windows.Forms.MessageBoxIcon]::$Icon
        $res = [System.Windows.Forms.MessageBox]::Show($top, $Text, $Title, $btnEnum, $iconEnum)
        $top.Dispose()
        return $res.ToString()
    } catch {
        return "Cancel"
    }
}

function Show-GameExeOrFolderPicker() {
    if ($NoGui -or ![Environment]::UserInteractive) { return "" }
    try {
        Add-Type -AssemblyName System.Windows.Forms | Out-Null
        $top = New-Object System.Windows.Forms.Form
        $top.TopMost = $true
        $top.StartPosition = "Manual"
        $top.Location = New-Object System.Drawing.Point(-32000, -32000)
        $top.Size = New-Object System.Drawing.Size(1, 1)
        $top.ShowInTaskbar = $false

        $dlg = New-Object System.Windows.Forms.OpenFileDialog
        $dlg.Title = "Select Game .EXE (or FidelityFX DLL inside the game folder)"
        $dlg.Filter = "Game EXE or FSR DLL (*.exe;*.dll)|*.exe;amd_fidelityfx*.dll|All Files (*.*)|*.*"
        $dlg.CheckFileExists = $true
        $dlg.DereferenceLinks = $true
        if (Test-Path "C:\Program Files (x86)") { $dlg.InitialDirectory = "C:\Program Files (x86)" }
        $res = $dlg.ShowDialog($top)
        $picked = if ($res -eq [System.Windows.Forms.DialogResult]::OK) { $dlg.FileName } else { "" }
        $dlg.Dispose()
        $top.Dispose()
        if ($picked -and (Test-Path $picked -PathType Leaf)) { return (Split-Path $picked -Parent) }
        return $picked
    } catch {
        return ""
    }
}

function Show-Fsr412FilePicker() {
    if ($NoGui -or ![Environment]::UserInteractive) { return "" }
    try {
        Add-Type -AssemblyName System.Windows.Forms | Out-Null
        $top = New-Object System.Windows.Forms.Form
        $top.TopMost = $true
        $top.StartPosition = "Manual"
        $top.Location = New-Object System.Drawing.Point(-32000, -32000)
        $top.Size = New-Object System.Drawing.Size(1, 1)
        $top.ShowInTaskbar = $false

        $dlg = New-Object System.Windows.Forms.OpenFileDialog
        $dlg.Title = "Select Official AMD FSR 4.1.2 DLL (~55 MB) or FidelityFX-SDK .ZIP"
        $dlg.Filter = "AMD FSR 4.1.2 DLL or SDK ZIP (*.dll;*.old;*.zip)|amd_fidelityfx_upscaler_dx12.dll*;fsr412_core.dll;fsr412_orig_*.dll;*.zip|All DLL/Backup Files (*.dll;*.old)|*.dll;*.old|All Files (*.*)|*.*"
        $dlDir = Join-Path $env:USERPROFILE "Downloads"
        if (Test-Path $dlDir) { $dlg.InitialDirectory = $dlDir }
        $dlg.CheckFileExists = $true
        $res = $dlg.ShowDialog($top)
        $picked = if ($res -eq [System.Windows.Forms.DialogResult]::OK) { $dlg.FileName } else { "" }
        $dlg.Dispose()
        $top.Dispose()
        return $picked
    } catch {
        return ""
    }
}

function Test-RxInv([string]$Text, [string]$Pattern) {
    if (!$Text) { return $false }
    return [System.Text.RegularExpressions.Regex]::IsMatch(
        $Text,
        $Pattern,
        [System.Text.RegularExpressions.RegexOptions]::IgnoreCase -bor [System.Text.RegularExpressions.RegexOptions]::CultureInvariant
    )
}

function Test-IsNoExcuseFgWrapper([string]$DllPath) {
    if (!$DllPath -or ![System.IO.File]::Exists($DllPath)) { return $false }
    $len = ([System.IO.FileInfo]::new($DllPath)).Length
    if ($len -lt 15MB) {
        $fvi = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($DllPath)
        if ($fvi.ProductName -like "*noexcuse-fg*" -or $fvi.FileDescription -like "*ML Frame Generation*" -or $fvi.OriginalFilename -like "*framegeneration*mlfg*") {
            return $true
        }
    }
    return $false
}

function Test-IsOurSrWrapper([string]$DllPath) {
    if (!$DllPath -or ![System.IO.File]::Exists($DllPath)) { return $false }
    if (Test-IsNoExcuseFgWrapper $DllPath) { return $false }
    $fvi = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($DllPath)
    if ($fvi.ProductName -like "*NoExcuse-SR*" -or $fvi.FileDescription -like "*NoExcuse-SR*") {
        return $true
    }
    # Scan head (up to 2 MiB) for ALL sizes (eliminates the 10-65 MiB blind spot on packed standalone builds!)
    try {
        $fs = [System.IO.File]::OpenRead($DllPath)
        try {
            $headLen = [int][Math]::Min(2097152L, $fs.Length)
            if ($headLen -gt 0) {
                $buf = New-Object byte[] $headLen
                $tot = 0
                while ($tot -lt $headLen) {
                    $r = $fs.Read($buf, $tot, $headLen - $tot)
                    if ($r -le 0) { break }
                    $tot += $r
                }
                $ascii = [System.Text.Encoding]::ASCII.GetString($buf, 0, $tot)
                if ($ascii.Contains("NoExcuseSR_HasTurbo") -or
                    $ascii.Contains("NoExcuseSR_GetMode") -or
                    $ascii.Contains("OptiPluginInit") -or
                    $ascii.Contains("fsr412_rdna3_opt.bin") -or
                    $ascii.Contains("[FSR4-OPT]") -or
                    $ascii.Contains("FSR412_RDNA3_Opt") -or
                    $ascii.Contains("NoExcuse-SR")) {
                    return $true
                }
            }
        } finally { $fs.Dispose() }
    } catch {}
    return $false
}

function Test-OfficialFsr412Dll([string]$DllPath) {
    if (!$DllPath -or ![System.IO.File]::Exists($DllPath)) { return $false }
    $len = ([System.IO.FileInfo]::new($DllPath)).Length
    if ($len -lt 40MB -or $len -gt 68MB) { return $false }
    if (Test-IsOurSrWrapper $DllPath) { return $false }
    $fvi = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($DllPath)
    if ($fvi.FileVersion -notlike "4.1.2.*") { return $false }
    # Verify valid AMD Authenticode signature so an unsigned packed proxy can NEVER pass as official AMD 4.1.2
    try {
        $sig = Get-AuthenticodeSignature -LiteralPath $DllPath -ErrorAction Stop
        if (!$sig -or $sig.Status -ne "Valid") { return $false }
        if (!$sig.SignerCertificate -or $sig.SignerCertificate.Subject -notmatch '(?i)Advanced Micro Devices') { return $false }
    } catch {
        return $false
    }
    return $true
}

function Download-SdkFileRobust([string]$Url, [string]$OutFile, [long]$MinBytes = 150MB) {
    if (Test-Path $OutFile) { Remove-Item $OutFile -Force -ErrorAction SilentlyContinue }
    try { [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12 -bor 0x3000 }
    catch { try { [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12 } catch {} }

    $curlExe = Join-Path $env:SystemRoot "System32\curl.exe"
    if (Test-Path $curlExe) {
        $progFlag = if ($NoGui -or ![Environment]::UserInteractive) { "-sS" } else { "-#" }
        & $curlExe -fL --retry 3 --retry-delay 2 --connect-timeout 20 $progFlag -o $OutFile $Url
        if ($LASTEXITCODE -eq 0 -and (Test-Path $OutFile) -and (Get-Item $OutFile).Length -ge $MinBytes) { return $true }
        Remove-Item $OutFile -Force -ErrorAction SilentlyContinue
    }
    try {
        Invoke-WebRequest -Uri $Url -OutFile $OutFile -UseBasicParsing -TimeoutSec 600
        if ((Test-Path $OutFile) -and (Get-Item $OutFile).Length -ge $MinBytes) { return $true }
    } catch {}
    Remove-Item $OutFile -Force -ErrorAction SilentlyContinue
    try {
        $wc = New-Object System.Net.WebClient
        $wc.Headers.Add("User-Agent", "NoExcuse-SR/2.1")
        $wc.DownloadFile($Url, $OutFile)
        $wc.Dispose()
        if ((Test-Path $OutFile) -and (Get-Item $OutFile).Length -ge $MinBytes) { return $true }
    } catch {}
    Remove-Item $OutFile -Force -ErrorAction SilentlyContinue
    return $false
}

function Expand-OfficialFsr412FromZip([string]$ZipPath) {
    if (!$ZipPath -or !(Test-Path $ZipPath -PathType Leaf)) { return "" }
    try {
        Add-Type -AssemblyName System.IO.Compression.FileSystem | Out-Null
        $zip = [System.IO.Compression.ZipFile]::OpenRead($ZipPath)
        try {
            $match = $zip.Entries | Where-Object {
                ($_.Length -gt 40MB) -and ($_.Name -match "(?i)^(amd_fidelityfx_upscaler_dx12\.dll|fsr412_core\.dll)$")
            } | Select-Object -First 1
            if (!$match) { return "" }
            $extDir = Join-Path $env:TEMP "noexcuse_sr_sdk_extract"
            New-Item -ItemType Directory -Path $extDir -Force | Out-Null
            $outDll = Join-Path $extDir "amd_fidelityfx_upscaler_dx12.dll"
            [System.IO.Compression.ZipFileExtensions]::ExtractToFile($match, $outDll, $true)
            if (Test-OfficialFsr412Dll $outDll) { return $outDll }
            return ""
        } finally {
            $zip.Dispose()
        }
    } catch {
        return ""
    }
}

function Download-OfficialFsr412FromSdk() {
    $tmpZip = Join-Path $env:TEMP "FidelityFX-SDK-2.4.0.zip"
    Write-Host ""
    Write-Host "[DOWNLOADING] Official AMD FidelityFX SDK v2.4.0 (~242 MB, open-source GitHub)..." -ForegroundColor Cyan
    Write-Host "  Source: $AmdSdkZipUrl" -ForegroundColor Gray
    Write-Host "  (Only the official ~55 MB FSR 4.1.2 DLL will be extracted; the temp ZIP is auto-removed.)" -ForegroundColor Gray
    if (Download-SdkFileRobust $AmdSdkZipUrl $tmpZip 150MB) {
        $ext = Expand-OfficialFsr412FromZip $tmpZip
        Remove-Item $tmpZip -Force -ErrorAction SilentlyContinue
        if ($ext) {
            Write-Host "[OK] Official AMD FSR 4.1.2 DLL extracted successfully!" -ForegroundColor Green
            return $ext
        }
    }
    Remove-Item $tmpZip -Force -ErrorAction SilentlyContinue
    return ""
}

function Get-UserDownloadsPath() {
    $dirs = [System.Collections.Generic.List[string]]::new()
    try {
        $sf = Get-ItemProperty "HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\User Shell Folders" -ErrorAction SilentlyContinue
        $regDl = $sf.'{374DE290-123F-4565-9164-39C4925E467B}'
        if ($regDl) {
            $exp = [Environment]::ExpandEnvironmentVariables($regDl).TrimEnd('\')
            if ($exp -and [System.IO.Directory]::Exists($exp)) { $dirs.Add($exp) }
        }
    } catch {}
    $defDl = (Join-Path $env:USERPROFILE "Downloads").TrimEnd('\')
    if ([System.IO.Directory]::Exists($defDl) -and !($dirs -contains $defDl)) { $dirs.Add($defDl) }
    return $dirs
}

function Test-IsExcludedScanPath([string]$Path) {
    if (!$Path) { return $true }
    if (Test-RxInv $Path '\\(yedek|belgeler|\$recycle\.bin|system volume information|windows|appdata|programdata|common files|windowsapps)(\\|$)') { return $true }
    if (Test-RxInv $Path '\\(tools|redmod|_original[^\\]*|_disabled[^\\]*|disabled[\s_-][^\\]*|[^\\]*_disabled_[^\\]*|original[\s_-]*files|clean[\s_-]*files|nodvd|crack|cracks|backup|backups|redist|_commonredist|directx|vcredist|prereq|prereqs|installers|crashpad|crashreporter|support|sdk|fidelityfx-sdk[^\\]*|noexcuse-fg[^\\]*|noexcuse-sr[^\\]*|rdna3-rdna2-fsr[^\\]*|rdna3-mlfg|\.egstore|\.git|node_modules)(\\|$)') { return $true }
    return $false
}

function Test-IsPrunedSubdirName([string]$LeafName, [bool]$AllowNoExcuseSkip = $true) {
    if (!$LeafName) { return $true }
    if (Test-RxInv $LeafName '^(yedek|belgeler|\$recycle\.bin|system volume information|windows|appdata|programdata|common files|tools|redmod|_original.*|_disabled.*|disabled[\s_-].*|.*_disabled_.*|original[\s_-]*files|clean[\s_-]*files|nodvd|crack|cracks|backup|backups|redist|_commonredist|directx|vcredist|prereq|prereqs|installers|crashpad|crashreporter|support|sdk|fidelityfx-sdk.*|\.egstore|\.git|node_modules|paks|movies|videos|audio|sound|sounds|localization|locales|saved|logs|shadercache|shader_cache|temp|tmp|cache|webcache|browsercache)$') {
        return $true
    }
    if ($AllowNoExcuseSkip -and (Test-RxInv $LeafName '^(noexcuse-fg|noexcuse-sr|rdna3-rdna2-fsr|rdna3-mlfg)')) {
        return $true
    }
    return $false
}

function Find-FsrDllsSafe([string]$RootDir, [int]$MaxDepth = 6, [string]$NameRegex = '^amd_fidelityfx_(upscaler_|loader_)?dx12\.dll$', [bool]$AllowToolsSkip = $true) {
    $results = [System.Collections.Generic.List[string]]::new()
    if (!$RootDir) { return $results }
    $normRoot = $RootDir.Replace('/', '\').TrimEnd('\')
    if ($normRoot -match '^[A-Za-z]:$') { return $results } # Never blindly scan a drive root!
    if (![System.IO.Directory]::Exists($normRoot)) { return $results }
    if (Test-IsExcludedScanPath $normRoot) { return $results }

    $q = [System.Collections.Generic.Queue[object]]::new()
    $q.Enqueue([pscustomobject]@{ Path = $normRoot; Depth = 0 })
    while ($q.Count -gt 0) {
        $cur = $q.Dequeue()
        $dPath = $cur.Path
        $depth = $cur.Depth
        try {
            foreach ($f in [System.IO.Directory]::EnumerateFiles($dPath, "*.*", [System.IO.SearchOption]::TopDirectoryOnly)) {
                $fn = [System.IO.Path]::GetFileName($f)
                if (Test-RxInv $fn $NameRegex) {
                    $results.Add($f)
                }
            }
        } catch {}
        if ($depth -lt $MaxDepth) {
            try {
                foreach ($sub in [System.IO.Directory]::EnumerateDirectories($dPath)) {
                    $leaf = [System.IO.Path]::GetFileName($sub)
                    if (Test-IsPrunedSubdirName $leaf $AllowToolsSkip) { continue }
                    try {
                        $attr = [System.IO.File]::GetAttributes($sub)
                        if (($attr -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { continue }
                    } catch {}
                    $q.Enqueue([pscustomobject]@{ Path = $sub; Depth = ($depth + 1) })
                }
            } catch {}
        }
    }
    return $results
}

function Normalize-GameDirPath([string]$Path) {
    if (!$Path) { return "" }
    $p = $Path.Trim().Trim('"').Replace('/', '\')
    if ($p.StartsWith('\\?\')) { $p = $p.Substring(4) }
    $p = $p.TrimEnd('\')
    if ($p -match '^[A-Za-z]:$') { return "" }
    return $p
}

$script:LibStopPattern = '^(steamapps|common|epic games|xboxgames|gog games|games|oyunlar|oyun|pc games|dodi|dodi-repacks|dodi games|fitgirl|fitgirl repacks|repacks|crack|cracked games|downloads|desktop|program files|program files \(x86\)|users|ea games|origin games|ubisoft game launcher|p2p|elamigos|portable games)$'

function Step-UpToGameRoot([string]$DirPath) {
    $d = Normalize-GameDirPath $DirPath
    if (!$d) { return "" }
    for ($u = 0; $u -lt 5; $u++) {
        $leaf = [System.IO.Path]::GetFileName($d)
        $par  = [System.IO.Path]::GetDirectoryName($d)
        if (!$par -or ($par -match '^[A-Za-z]:\\?$')) { break }
        $parLeaf = [System.IO.Path]::GetFileName($par)
        if (Test-RxInv $parLeaf $script:LibStopPattern) { break }
        if (Test-RxInv $leaf '^(bin|bin64|x64|x86_64|x64_dx12|dx12|win64|win_x64|win_x64_dx12|win64_shipping|binaries|engine|shipping|content|retail|plugins|marketplace|runtime|thirdparty|amd|fsr|fsr3|fsr4|fidelityfx|ffx|windowsnoeditor|game|pc|release|build|dist)$') {
            $wasBinaries = Test-RxInv $leaf '^binaries$'
            $d = $par
            if ($wasBinaries) {
                $ueParent = [System.IO.Path]::GetDirectoryName($d)
                if ($ueParent -and ($ueParent -notmatch '^[A-Za-z]:\\?$') -and ([System.IO.Directory]::Exists((Join-Path $ueParent "Engine")))) {
                    $ueParentLeaf = [System.IO.Path]::GetFileName($ueParent)
                    if (!(Test-RxInv $ueParentLeaf $script:LibStopPattern)) { $d = $ueParent }
                }
            }
        } else { break }
    }
    return $d
}

function Get-XboxGamingRootPath([string]$DriveRoot) {
    $gr = Join-Path $DriveRoot ".GamingRoot"
    if (![System.IO.File]::Exists($gr)) { return "" }
    try {
        $bytes = [System.IO.File]::ReadAllBytes($gr)
        if ($bytes.Length -le 8) { return "" }
        $rel = [System.Text.Encoding]::Unicode.GetString($bytes, 8, $bytes.Length - 8).Trim([char]0, ' ', '\', '/')
        if (!$rel) { return "" }
        $full = Normalize-GameDirPath (Join-Path $DriveRoot $rel)
        if ($full -and [System.IO.Directory]::Exists($full)) { return $full }
    } catch {}
    return ""
}

function Get-XboxDisplayNameFromContent([string]$DirPath) {
    $probe = $DirPath
    for ($i = 0; $i -lt 5 -and $probe; $i++) {
        $cfg = Join-Path $probe "MicrosoftGame.config"
        if ([System.IO.File]::Exists($cfg)) {
            try {
                [xml]$xml = Get-Content -LiteralPath $cfg -Raw -Encoding UTF8 -ErrorAction SilentlyContinue
                $dn = $xml.Game.ShellVisuals.DefaultDisplayName
                if ($dn -and ($dn -notmatch '^(?i)ms-resource:')) { return $dn.Trim() }
            } catch {}
            $parentOfContent = [System.IO.Path]::GetDirectoryName($probe)
            if ($parentOfContent -and ([System.IO.Path]::GetFileName($probe) -match '(?i)^content$')) {
                return [System.IO.Path]::GetFileName($parentOfContent)
            }
        }
        $probe = [System.IO.Path]::GetDirectoryName($probe)
    }
    return ""
}

function Get-GameDiscoveryContext() {
    $entries = [System.Collections.Generic.List[object]]::new()
    $seenRoots = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $metaByPath = @{}

    $addRoot = {
        param([string]$Path, [string]$Source, [int]$Depth = 6, [string]$DisplayName = "")
        $np = Normalize-GameDirPath $Path
        if (!$np -or ![System.IO.Directory]::Exists($np)) { return }
        if (Test-IsExcludedScanPath $np) { return }
        if ($DisplayName -and (!$metaByPath.ContainsKey($np) -or !$metaByPath[$np].Name)) {
            $metaByPath[$np] = [pscustomobject]@{ Name = $DisplayName.Trim(); Source = $Source }
        } elseif ($Source -and !$metaByPath.ContainsKey($np)) {
            $metaByPath[$np] = [pscustomobject]@{ Name = ""; Source = $Source }
        }
        if ($seenRoots.Add($np)) {
            $entries.Add([pscustomobject]@{ Path = $np; Source = $Source; Depth = $Depth })
        }
    }

    $fixedDrives = @()
    try {
        $fixedDrives = @([System.IO.DriveInfo]::GetDrives() | Where-Object { $_.DriveType -eq 'Fixed' -and $_.IsReady } | ForEach-Object { $_.Name })
    } catch {
        $fixedDrives = @("C:\")
    }

    # 1) STEAM
    $steamRoots = [System.Collections.Generic.List[string]]::new()
    foreach ($sk in @(
        @{ Key = "HKCU:\Software\Valve\Steam"; Val = "SteamPath" },
        @{ Key = "HKLM:\SOFTWARE\WOW6432Node\Valve\Steam"; Val = "InstallPath" },
        @{ Key = "HKLM:\SOFTWARE\Valve\Steam"; Val = "InstallPath" }
    )) {
        try {
            $sv = (Get-ItemProperty $sk.Key -ErrorAction SilentlyContinue).($sk.Val)
            $nsv = Normalize-GameDirPath $sv
            if ($nsv -and [System.IO.Directory]::Exists($nsv) -and !($steamRoots -contains $nsv)) { $steamRoots.Add($nsv) }
        } catch {}
    }
    foreach ($defSteam in @("C:\Program Files (x86)\Steam", "C:\Program Files\Steam")) {
        if ([System.IO.Directory]::Exists($defSteam) -and !($steamRoots -contains $defSteam)) { $steamRoots.Add($defSteam) }
    }
    $steamLibs = [System.Collections.Generic.List[string]]::new()
    foreach ($sr in $steamRoots) {
        if (!($steamLibs -contains $sr)) { $steamLibs.Add($sr) }
        $vdf = Join-Path $sr "steamapps\libraryfolders.vdf"
        if ([System.IO.File]::Exists($vdf)) {
            $txt = Get-Content -LiteralPath $vdf -Raw -Encoding UTF8 -ErrorAction SilentlyContinue
            foreach ($m in [regex]::Matches($txt, '"path"\s+"([^"]+)"')) {
                $lp = Normalize-GameDirPath ($m.Groups[1].Value.Replace("\\", "\"))
                if ($lp -and [System.IO.Directory]::Exists($lp) -and !($steamLibs -contains $lp)) { $steamLibs.Add($lp) }
            }
            foreach ($m in [regex]::Matches($txt, '"\d+"\s+"([A-Za-z]:\\\\[^"]+)"')) {
                $lp = Normalize-GameDirPath ($m.Groups[1].Value.Replace("\\", "\"))
                if ($lp -and [System.IO.Directory]::Exists($lp) -and !($steamLibs -contains $lp)) { $steamLibs.Add($lp) }
            }
        }
    }
    foreach ($sl in $steamLibs) {
        $sa = Join-Path $sl "steamapps"
        $common = Join-Path $sa "common"
        if ([System.IO.Directory]::Exists($sa)) {
            foreach ($acf in (Get-ChildItem -LiteralPath $sa -Filter "appmanifest_*.acf" -File -ErrorAction SilentlyContinue)) {
                try {
                    $at = Get-Content -LiteralPath $acf.FullName -Raw -Encoding UTF8 -ErrorAction SilentlyContinue
                    $nm = if ($at -match '"name"\s+"([^"]+)"') { $matches[1] } else { "" }
                    $id = if ($at -match '"installdir"\s+"([^"]+)"') { $matches[1] } else { "" }
                    if ($nm -and $id) {
                        $gd = Normalize-GameDirPath (Join-Path $common $id)
                        if ($gd -and [System.IO.Directory]::Exists($gd)) {
                            $metaByPath[$gd] = [pscustomobject]@{ Name = $nm; Source = "Steam" }
                        }
                    }
                } catch {}
            }
        }
        & $addRoot $common "Steam" 6 ""
    }

    # 2) EPIC GAMES
    $egl2Dir = Join-Path $env:LOCALAPPDATA "com.epicgames.eglv2"
    $egl2Jsonl = Join-Path $egl2Dir "installations.jsonl"
    if ([System.IO.File]::Exists($egl2Jsonl)) {
        try {
            $activeEgl2 = @{}
            foreach ($line in [System.IO.File]::ReadLines($egl2Jsonl, [System.Text.Encoding]::UTF8)) {
                if (!$line -or !$line.Trim().StartsWith('{')) { continue }
                try {
                    $ev = $line | ConvertFrom-Json
                    if (!$ev -or !$ev.installationId) { continue }
                    if ($ev.deleted -eq $true) { $activeEgl2.Remove($ev.installationId) }
                    elseif ($ev.dir) { $activeEgl2[$ev.installationId] = $ev }
                } catch {}
            }
            foreach ($ev in $activeEgl2.Values) {
                if ($ev.dir) { & $addRoot $ev.dir "Epic" 7 "" }
            }
        } catch {}
    }
    $egl2Set = Join-Path $egl2Dir "settings\app-settings.json"
    if ([System.IO.File]::Exists($egl2Set)) {
        try {
            $es = Get-Content -LiteralPath $egl2Set -Raw -Encoding UTF8 -ErrorAction SilentlyContinue | ConvertFrom-Json
            if ($es -and $es.defaultInstallDir) { & $addRoot $es.defaultInstallDir "Epic" 6 "" }
        } catch {}
    }
    $epicManifestDirs = [System.Collections.Generic.List[string]]::new()
    $pdEpic = Join-Path $env:ProgramData "Epic\EpicGamesLauncher\Data\Manifests"
    if ([System.IO.Directory]::Exists($pdEpic)) { $epicManifestDirs.Add($pdEpic) }
    foreach ($ek in @("HKLM:\SOFTWARE\WOW6432Node\Epic Games\EpicGamesLauncher", "HKLM:\SOFTWARE\Epic Games\EpicGamesLauncher")) {
        try {
            $adp = (Get-ItemProperty $ek -ErrorAction SilentlyContinue).AppDataPath
            if ($adp) {
                $md = Normalize-GameDirPath (Join-Path $adp "Manifests")
                if ($md -and [System.IO.Directory]::Exists($md) -and !($epicManifestDirs -contains $md)) { $epicManifestDirs.Add($md) }
            }
        } catch {}
    }
    foreach ($emd in $epicManifestDirs) {
        foreach ($mf in (Get-ChildItem -LiteralPath $emd -Filter "*.item" -File -ErrorAction SilentlyContinue)) {
            try {
                $obj = Get-Content -LiteralPath $mf.FullName -Raw -Encoding UTF8 -ErrorAction SilentlyContinue | ConvertFrom-Json
                if (!$obj -or !$obj.InstallLocation) { continue }
                if ($obj.bIsIncompleteInstall -eq $true) { continue }
                if ($obj.AppCategories -and ($obj.AppCategories -contains "engines") -and !($obj.AppCategories -contains "games")) { continue }
                $dn = if ($obj.DisplayName) { [string]$obj.DisplayName } else { "" }
                & $addRoot ([string]$obj.InstallLocation) "Epic" 7 $dn
            } catch {}
        }
    }
    $epicDat = Join-Path $env:ProgramData "Epic\UnrealEngineLauncher\LauncherInstalled.dat"
    if ([System.IO.File]::Exists($epicDat)) {
        try {
            $edObj = Get-Content -LiteralPath $epicDat -Raw -Encoding UTF8 -ErrorAction SilentlyContinue | ConvertFrom-Json
            if ($edObj -and $edObj.InstallationList) {
                foreach ($it in $edObj.InstallationList) {
                    if ($it.InstallLocation -and ($it.AppName -notmatch '^UE_')) {
                        & $addRoot ([string]$it.InstallLocation) "Epic" 7 ""
                    }
                }
            }
        } catch {}
    }
    foreach ($legJson in @(
        (Join-Path $env:APPDATA "heroic\legendaryConfig\legendary\installed.json"),
        (Join-Path $env:USERPROFILE ".config\legendary\installed.json")
    )) {
        if ([System.IO.File]::Exists($legJson)) {
            try {
                $lj = Get-Content -LiteralPath $legJson -Raw -Encoding UTF8 -ErrorAction SilentlyContinue | ConvertFrom-Json
                if ($lj) {
                    foreach ($prop in $lj.PSObject.Properties) {
                        $val = $prop.Value
                        if ($val -and $val.install_path) {
                            $t = if ($val.title) { [string]$val.title } else { "" }
                            & $addRoot ([string]$val.install_path) "Epic" 7 $t
                        }
                    }
                }
            } catch {}
        }
    }
    & $addRoot (Join-Path $env:USERPROFILE "Epic Games") "Epic" 6 ""
    foreach ($drv in $fixedDrives) {
        foreach ($sub in @("Epic Games", "Program Files\Epic Games", "Program Files (x86)\Epic Games")) {
            & $addRoot (Join-Path $drv $sub) "Epic" 6 ""
        }
    }

    # 3) XBOX / PC GAME PASS
    foreach ($drv in $fixedDrives) {
        $grPath = Get-XboxGamingRootPath $drv
        if ($grPath) { & $addRoot $grPath "Xbox" 7 "" }
        & $addRoot (Join-Path $drv "XboxGames") "Xbox" 7 ""
    }
    $xbReg = "HKLM:\SOFTWARE\Microsoft\GamingServices\PackageRepository\Root"
    if (Test-Path $xbReg) {
        try {
            foreach ($sub in (Get-ChildItem $xbReg -Recurse -ErrorAction SilentlyContinue)) {
                $rp = (Get-ItemProperty $sub.PSPath -ErrorAction SilentlyContinue).Root
                if ($rp) {
                    $nrp = Normalize-GameDirPath $rp
                    if ($nrp -and ($nrp -notmatch '(?i)\\WindowsApps(\\|$)') -and [System.IO.Directory]::Exists($nrp)) {
                        & $addRoot $nrp "Xbox" 7 ""
                    }
                }
            }
        } catch {}
    }

    # 4) GOG
    foreach ($gogKey in @("HKLM:\SOFTWARE\WOW6432Node\GOG.com\Games", "HKLM:\SOFTWARE\GOG.com\Games")) {
        if (Test-Path $gogKey) {
            foreach ($sub in (Get-ChildItem $gogKey -ErrorAction SilentlyContinue)) {
                try {
                    $pr = Get-ItemProperty $sub.PSPath -ErrorAction SilentlyContinue
                    $gp = if ($pr.path) { [string]$pr.path } elseif ($pr.workingDir) { [string]$pr.workingDir } elseif ($pr.exe) { [System.IO.Path]::GetDirectoryName([string]$pr.exe) } else { "" }
                    $gn = if ($pr.gameName) { [string]$pr.gameName } else { "" }
                    if ($gp) { & $addRoot $gp "GOG" 7 $gn }
                } catch {}
            }
        }
    }
    $gogCfg = Join-Path $env:ProgramData "GOG.com\Galaxy\config.json"
    if ([System.IO.File]::Exists($gogCfg)) {
        try {
            $gc = Get-Content -LiteralPath $gogCfg -Raw -Encoding UTF8 -ErrorAction SilentlyContinue | ConvertFrom-Json
            if ($gc -and $gc.libraryPath) { & $addRoot ([string]$gc.libraryPath) "GOG" 6 "" }
        } catch {}
    }
    $heroicGog = Join-Path $env:APPDATA "heroic\gog_store\installed.json"
    if ([System.IO.File]::Exists($heroicGog)) {
        try {
            $hg = Get-Content -LiteralPath $heroicGog -Raw -Encoding UTF8 -ErrorAction SilentlyContinue | ConvertFrom-Json
            if ($hg -and $hg.installed) {
                foreach ($it in $hg.installed) {
                    if ($it.install_path) { & $addRoot ([string]$it.install_path) "GOG" 7 "" }
                }
            }
        } catch {}
    }
    foreach ($drv in $fixedDrives) {
        foreach ($sub in @("GOG Games", "Program Files (x86)\GOG Galaxy\Games", "Program Files\GOG Galaxy\Games", "Games\GOG")) {
            & $addRoot (Join-Path $drv $sub) "GOG" 6 ""
        }
    }

    # 5) UBISOFT / EA / ROCKSTAR
    foreach ($ubKey in @("HKLM:\SOFTWARE\WOW6432Node\Ubisoft\Launcher\Installs", "HKLM:\SOFTWARE\Ubisoft\Launcher\Installs")) {
        if (Test-Path $ubKey) {
            foreach ($sub in (Get-ChildItem $ubKey -ErrorAction SilentlyContinue)) {
                $up = (Get-ItemProperty $sub.PSPath -ErrorAction SilentlyContinue).InstallDir
                if ($up) { & $addRoot ([string]$up) "Ubisoft" 6 "" }
            }
        }
    }
    foreach ($eaKey in @("HKLM:\SOFTWARE\EA Games", "HKLM:\SOFTWARE\WOW6432Node\EA Games")) {
        if (Test-Path $eaKey) {
            foreach ($sub in (Get-ChildItem $eaKey -ErrorAction SilentlyContinue)) {
                $ep = (Get-ItemProperty $sub.PSPath -ErrorAction SilentlyContinue).'Install Dir'
                if ($ep) { & $addRoot ([string]$ep) "EA" 6 "" }
            }
        }
    }
    foreach ($rkKey in @("HKLM:\SOFTWARE\WOW6432Node\Rockstar Games", "HKLM:\SOFTWARE\Rockstar Games")) {
        if (Test-Path $rkKey) {
            foreach ($sub in (Get-ChildItem $rkKey -ErrorAction SilentlyContinue)) {
                $rp = (Get-ItemProperty $sub.PSPath -ErrorAction SilentlyContinue).InstallFolder
                if ($rp) { & $addRoot ([string]$rp) "Rockstar" 6 "" }
            }
        }
    }

    # 6) DOWNLOADS + DODI + FITGIRL + CUSTOM GAME LIBRARIES
    foreach ($dlDir in (Get-UserDownloadsPath)) { & $addRoot $dlDir "Downloads" 5 "" }
    foreach ($drv in $fixedDrives) {
        foreach ($pair in @(
            @("Program Files (x86)\DODI-Repacks", "DODI"), @("Program Files\DODI-Repacks", "DODI"),
            @("DODI-Repacks", "DODI"), @("DODI Games", "DODI"), @("DODI", "DODI"),
            @("Program Files (x86)\FitGirl Repacks", "FitGirl"), @("Program Files\FitGirl Repacks", "FitGirl"),
            @("FitGirl Repacks", "FitGirl"), @("FitGirl", "FitGirl"),
            @("ElAmigos", "Repack"), @("Repacks", "Repack"),
            @("Games", "Custom"), @("Oyunlar", "Custom"), @("Oyun", "Custom"), @("PC Games", "Custom"),
            @("Crack", "Custom"), @("Cracked Games", "Custom"), @("Portable Games", "Custom"), @("P2P", "Custom"),
            @("Program Files\EA Games", "EA"), @("EA Games", "EA"), @("Origin Games", "EA"),
            @("Program Files (x86)\Ubisoft\Ubisoft Game Launcher\games", "Ubisoft")
        )) {
            & $addRoot (Join-Path $drv $pair[0]) $pair[1] 6 ""
        }
    }

    # 7) WINDOWS UNINSTALL REGISTRY
    $nonGameVendorRx = '\\(Windows|Microsoft|Common Files|Google|Adobe|NVIDIA|AMD|Intel|ASUS|MSI|Corsair|Logitech|Razer|SteelSeries|Realtek|Git|Python|Nodejs|Docker|JetBrains|VS Code|7-Zip|WinRAR|VLC|OBS|Discord|Spotify|Telegram|Mozilla|Brave|Opera|Steam|Epic Games|GOG Galaxy|Ubisoft|Electronic Arts|Riot Vanguard|Windows Media Player|WindowsInstallationAssistant)(\\|$)'
    foreach ($uKey in @(
        "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall",
        "HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall",
        "HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"
    )) {
        if (!(Test-Path $uKey)) { continue }
        foreach ($sub in (Get-ChildItem $uKey -ErrorAction SilentlyContinue)) {
            try {
                $pr = Get-ItemProperty $sub.PSPath -ErrorAction SilentlyContinue
                $loc = Normalize-GameDirPath ([string]$pr.InstallLocation)
                if (!$loc -and $pr.DisplayIcon) {
                    $di = ([string]$pr.DisplayIcon).Split(',')[0].Trim().Trim('"')
                    if ((Test-RxInv $di '\.exe$') -and [System.IO.File]::Exists($di)) {
                        $loc = Normalize-GameDirPath ([System.IO.Path]::GetDirectoryName($di))
                    }
                }
                if (!$loc -or (Test-RxInv $loc $nonGameVendorRx) -or (Test-IsExcludedScanPath $loc)) { continue }
                if (($loc.TrimEnd('\') -split '\\').Count -lt 3) { continue }
                if (![System.IO.Directory]::Exists($loc)) { continue }
                $dn = if ($pr.DisplayName) { ([string]$pr.DisplayName) -replace '(?i)\s*(version\s+[\d\.]+|\(build.*\))$', '' } else { "" }
                $src = if ((Test-RxInv $loc 'dodi') -or (Test-RxInv $dn 'dodi')) { "DODI" }
                       elseif ((Test-RxInv $loc 'fitgirl') -or (Test-RxInv $dn 'fitgirl')) { "FitGirl" }
                       elseif (Test-RxInv $loc 'gog') { "GOG" }
                       else { "Installed" }
                & $addRoot (Step-UpToGameRoot $loc) $src 6 $dn
            } catch {}
        }
    }

    # 8) GAMECONFIGSTORE & DIRECTX USER GPU PREFS
    if (Test-Path "HKCU:\System\GameConfigStore\Children") {
        foreach ($sub in (Get-ChildItem "HKCU:\System\GameConfigStore\Children" -ErrorAction SilentlyContinue)) {
            try {
                $exe = (Get-ItemProperty $sub.PSPath -ErrorAction SilentlyContinue).MatchedExeFullPath
                if (!$exe -or !(Test-RxInv $exe '\.exe$') -or (Test-RxInv $exe $nonGameVendorRx) -or (Test-IsExcludedScanPath $exe)) { continue }
                if (![System.IO.File]::Exists($exe)) { continue }
                $gRoot = Step-UpToGameRoot ([System.IO.Path]::GetDirectoryName($exe))
                if ($gRoot -and !(Test-RxInv $gRoot $nonGameVendorRx)) {
                    $src = if (Test-RxInv $gRoot 'dodi') { "DODI" } elseif (Test-RxInv $gRoot 'fitgirl') { "FitGirl" }
                           elseif (Test-RxInv $gRoot 'epic games') { "Epic" } elseif (Test-RxInv $gRoot 'xboxgames') { "Xbox" }
                           elseif (Test-RxInv $gRoot 'gog') { "GOG" } elseif (Test-RxInv $gRoot 'steamapps') { "Steam" }
                           elseif (Test-RxInv $gRoot 'downloads') { "Downloads" } else { "Detected" }
                    & $addRoot $gRoot $src 6 ""
                }
            } catch {}
        }
    }
    if (Test-Path "HKCU:\Software\Microsoft\DirectX\UserGpuPreferences") {
        try {
            $gpProps = Get-ItemProperty "HKCU:\Software\Microsoft\DirectX\UserGpuPreferences" -ErrorAction SilentlyContinue
            foreach ($p in $gpProps.PSObject.Properties) {
                $exe = $p.Name
                if ((Test-RxInv $exe '^[A-Za-z]:\\.*\.exe$') -and !(Test-RxInv $exe $nonGameVendorRx) -and !(Test-IsExcludedScanPath $exe) -and [System.IO.File]::Exists($exe)) {
                    $gRoot = Step-UpToGameRoot ([System.IO.Path]::GetDirectoryName($exe))
                    if ($gRoot -and !(Test-RxInv $gRoot $nonGameVendorRx)) { & $addRoot $gRoot "Detected" 6 "" }
                }
            }
        } catch {}
    }

    # 9) DESKTOP & START MENU SHORTCUTS
    try {
        $sh = New-Object -ComObject WScript.Shell
        $userDesk   = Normalize-GameDirPath ([Environment]::GetFolderPath("Desktop"))
        $commonDesk = Normalize-GameDirPath ([Environment]::GetFolderPath("CommonDesktopDirectory"))
        $lnkDirs = @($userDesk, $commonDesk, [Environment]::GetFolderPath("Programs"), [Environment]::GetFolderPath("CommonPrograms")) |
            Where-Object { $_ -and [System.IO.Directory]::Exists($_) } | Select-Object -Unique
        foreach ($ld in $lnkDirs) {
            foreach ($lnk in (Get-ChildItem -LiteralPath $ld -Recurse -Depth 2 -Filter "*.lnk" -File -ErrorAction SilentlyContinue)) {
                try {
                    if (Test-RxInv $lnk.Name '(unins|remove|kald|readme|website|url|help|manual|support)') { continue }
                    $tgt = $sh.CreateShortcut($lnk.FullName).TargetPath
                    if (!$tgt -or !(Test-RxInv $tgt '\.exe$') -or ![System.IO.File]::Exists($tgt)) { continue }
                    if ((Test-RxInv $tgt $nonGameVendorRx) -or (Test-IsExcludedScanPath $tgt)) { continue }
                    if (Test-RxInv ([System.IO.Path]::GetFileName($tgt)) '(unins|setup|redist|crash|updater)') { continue }
                    $gRoot = Step-UpToGameRoot ([System.IO.Path]::GetDirectoryName($tgt))
                    if (!$gRoot -or ($gRoot -eq $userDesk) -or ($gRoot -eq $commonDesk)) { continue }
                    if (!(Test-RxInv $gRoot $nonGameVendorRx)) {
                        $src = if (Test-RxInv $gRoot 'dodi') { "DODI" } elseif (Test-RxInv $gRoot 'fitgirl') { "FitGirl" }
                               elseif (Test-RxInv $gRoot 'epic games') { "Epic" } elseif (Test-RxInv $gRoot 'xboxgames') { "Xbox" }
                               elseif (Test-RxInv $gRoot 'gog') { "GOG" } elseif (Test-RxInv $gRoot 'downloads') { "Downloads" }
                               else { "Shortcut" }
                        & $addRoot $gRoot $src 6 ""
                    }
                } catch {}
            }
        }
    } catch {}

    return [pscustomobject]@{ Roots = $entries; Meta = $metaByPath }
}

function Find-OfficialFsr412InUserDownloads() {
    $uDirs = [System.Collections.Generic.List[string]]::new()
    foreach ($dl in (Get-UserDownloadsPath)) { if (!($uDirs -contains $dl)) { $uDirs.Add($dl) } }
    $desk = (Join-Path $env:USERPROFILE "Desktop").TrimEnd('\')
    if ([System.IO.Directory]::Exists($desk) -and !($uDirs -contains $desk)) { $uDirs.Add($desk) }
    foreach ($uDir in $uDirs) {
        if (![System.IO.Directory]::Exists($uDir)) { continue }
        $hits = Find-FsrDllsSafe $uDir 4 '(?i)^(amd_fidelityfx_upscaler_dx12(\.dll\.old|_orig\.dll|\.dll)|fsr412_core\.dll)$' $true
        foreach ($h in $hits) {
            if (Test-OfficialFsr412Dll $h) { return $h }
        }
        $zips = Get-ChildItem -LiteralPath $uDir -File -Filter "*.zip" -ErrorAction SilentlyContinue |
            Where-Object { ($_.Length -gt 40MB) -and ($_.Name -match "(?i)(fidelityfx|fsr|amd|ffx)") } |
            Sort-Object LastWriteTime -Descending | Select-Object -First 8
        foreach ($z in $zips) {
            $ext = Expand-OfficialFsr412FromZip $z.FullName
            if ($ext) {
                Write-Host "[FOUND] Official AMD FSR 4.1.2 DLL extracted from archive: $($z.Name)" -ForegroundColor Cyan
                return $ext
            }
        }
    }
    return ""
}

function Find-OfficialFsr412InLibraries() {
    $ctx = Get-GameDiscoveryContext
    foreach ($e in $ctx.Roots) {
        $hits = Find-FsrDllsSafe $e.Path $e.Depth '(?i)^(amd_fidelityfx_upscaler_dx12(\.dll\.old|_orig\.dll|\.dll)|fsr412_core\.dll)$' $true
        foreach ($h in $hits) {
            if (Test-OfficialFsr412Dll $h) { return $h }
        }
    }
    return Find-OfficialFsr412InUserDownloads
}

function Prompt-OfficialFsr412Dll() {
    Write-Host ""
    Write-Host "[INFO] Official AMD FSR 4.1.2 (~55 MB) DLL was not found during auto-scan." -ForegroundColor Yellow
    Write-Host "  (Installed games may ship older FSR 4.1.1 / 4.0.x / 3.1.x; official 4.1.2.4555 is required.)" -ForegroundColor Yellow
    Write-Host "  Source: $AmdSdkUrl" -ForegroundColor Cyan
    if ($NoGui -or ![Environment]::UserInteractive) { return "" }

    while ($true) {
        $msg = "Official AMD FSR 4.1.2 (~55 MB) DLL was not found on this PC.`r`n`r`n" +
               "What would you like to do?`r`n" +
               "- YES [Recommended]: Automatically download & set up official AMD FidelityFX SDK v2.4.0 (~242 MB, zero browser needed!)`r`n" +
               "- NO: Browse and select an existing .dll or FidelityFX-SDK .zip on my PC`r`n" +
               "- CANCEL: Abort setup"
        $ans = Show-TopMessageBox $msg "Official AMD FSR 4.1.2 Needed" "YesNoCancel" "Question"
        if ($ans -eq "Cancel") { return "" }
        if ($ans -eq "Yes") {
            $autoSdk = Download-OfficialFsr412FromSdk
            if ($autoSdk) { return $autoSdk }
            $failMsg = "Automatic SDK download failed (offline or connection blocked).`r`n`r`n" +
                       "Would you like to download it in your browser instead?`r`n" +
                       "- YES: Open direct SDK download in browser`r`n" +
                       "- NO: Browse for a local .dll or .zip file`r`n" +
                       "- CANCEL: Abort"
            $fAns = Show-TopMessageBox $failMsg "Download Failed" "YesNoCancel" "Warning"
            if ($fAns -eq "Cancel") { return "" }
            if ($fAns -eq "Yes") {
                try { Start-Process $AmdSdkZipUrl | Out-Null } catch { try { Start-Process $AmdSdkUrl | Out-Null } catch {} }
                $wRes = Show-TopMessageBox "Download started in your browser. Click OK once the download finishes." "Waiting for Download" "OKCancel" "Information"
                if ($wRes -eq "Cancel") { return "" }
                $autoFound = Find-OfficialFsr412InUserDownloads
                if ($autoFound) { return $autoFound }
            }
        }
        $picked = Show-Fsr412FilePicker
        if (!$picked) { continue }
        $picked = $picked.Trim('"').Trim()
        if ($picked -match "(?i)\.zip$") {
            $ext = Expand-OfficialFsr412FromZip $picked
            if ($ext) { return $ext }
            $rZip = Show-TopMessageBox "Could not find official AMD FSR 4.1.2 (~55 MB) 'amd_fidelityfx_upscaler_dx12.dll' inside:`r`n$picked`r`n`r`nTry selecting another file?" "Invalid ZIP Archive" "RetryCancel" "Error"
            if ($rZip -eq "Cancel") { return "" }
            continue
        }
        if (Test-OfficialFsr412Dll $picked) { return $picked }
        $szMB = if (Test-Path $picked -PathType Leaf) { [math]::Round((Get-Item $picked).Length / 1MB, 2) } else { 0 }
        $verTxt = try { ([System.Diagnostics.FileVersionInfo]::GetVersionInfo($picked)).FileVersion } catch { "unknown" }
        $rErr = Show-TopMessageBox "Selected file version is '$verTxt' ($szMB MB) — NOT official AMD FSR 4.1.2 (~55 MB, 4.1.2.x)!`r`n`r`nFile: $picked`r`nTry again?" "Wrong DLL Selected" "RetryCancel" "Error"
        if ($rErr -eq "Cancel") { return "" }
    }
}

function Test-HasRealGameExeInDir([string]$Dir) {
    if (!$Dir -or ![System.IO.Directory]::Exists($Dir)) { return $false }
    try {
        foreach ($f in [System.IO.Directory]::EnumerateFiles($Dir, "*.exe", [System.IO.SearchOption]::TopDirectoryOnly)) {
            $fn = [System.IO.Path]::GetFileName($f)
            if (!(Test-RxInv $fn '(unins|setup|prereq|redist|vcredist|dxsetup|crashreport|crashpad|updater|7z|rar|installer)')) { return $true }
        }
    } catch {}
    return $false
}

function Test-HasRealGameExeNear([string]$DllDir) {
    $probe = $DllDir
    for ($i = 0; $i -lt 4 -and $probe; $i++) {
        if ($probe -match '^[A-Za-z]:\\?$') { break }
        $leaf = [System.IO.Path]::GetFileName($probe)
        if ($i -gt 0 -and (Test-RxInv $leaf $script:LibStopPattern)) { break }
        if (Test-HasRealGameExeInDir $probe) { return $true }
        $probe = [System.IO.Path]::GetDirectoryName($probe)
    }
    return $false
}

function Get-InstalledFsrGames() {
    $rawFound = [System.Collections.Generic.List[object]]::new()
    $seenDirs = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $ctx = Get-GameDiscoveryContext
    $normScriptDir = Normalize-GameDirPath $ScriptDir
    $normCacheDir  = Normalize-GameDirPath $LocalCache
    $userDesk      = Normalize-GameDirPath ([Environment]::GetFolderPath("Desktop"))
    $commonDesk    = Normalize-GameDirPath ([Environment]::GetFolderPath("CommonDesktopDirectory"))

    foreach ($r in $ctx.Roots) {
        $hits = Find-FsrDllsSafe $r.Path $r.Depth '^amd_fidelityfx_(upscaler_|loader_)?dx12\.dll$' $true
        foreach ($h in $hits) {
            $dir = Normalize-GameDirPath ([System.IO.Path]::GetDirectoryName($h))
            if (!$dir -or !$seenDirs.Add($dir)) { continue }
            if (Test-IsExcludedScanPath $dir) { continue }
            if (($dir -eq $userDesk) -or ($dir -eq $commonDesk)) { continue }
            if ($normScriptDir -and ($dir -eq $normScriptDir -or $dir.StartsWith("$normScriptDir\", [System.StringComparison]::OrdinalIgnoreCase))) { continue }
            if ($normCacheDir -and ($dir -eq $normCacheDir -or $dir.StartsWith("$normCacheDir\", [System.StringComparison]::OrdinalIgnoreCase))) { continue }
            $hasLocalExe = Test-HasRealGameExeInDir $dir
            if (!$hasLocalExe -and (
                [System.IO.File]::Exists((Join-Path $dir "install_game.ps1")) -or
                [System.IO.File]::Exists((Join-Path $dir "build.ps1")))) { continue }
            if (!$hasLocalExe -and !(Test-HasRealGameExeNear $dir)) { continue }

            $gameName = ""
            $gameSrc  = $r.Source
            $bestMatchLen = 0
            foreach ($mk in $ctx.Meta.Keys) {
                if (($dir -eq $mk) -or $dir.StartsWith("$mk\", [System.StringComparison]::OrdinalIgnoreCase)) {
                    $m = $ctx.Meta[$mk]
                    if ($mk.Length -gt $bestMatchLen) {
                        $bestMatchLen = $mk.Length
                        if ($m.Name) { $gameName = $m.Name }
                        if ($m.Source) { $gameSrc = $m.Source }
                    }
                }
            }
            if (!$gameName -and ($gameSrc -eq "Xbox" -or (Test-RxInv $dir '\\Content(\\|$)'))) {
                $xbName = Get-XboxDisplayNameFromContent $dir
                if ($xbName) { $gameName = $xbName; $gameSrc = "Xbox" }
            }
            if (!$gameName) {
                $cleanRoot = Step-UpToGameRoot $dir
                $gameName = [System.IO.Path]::GetFileName($cleanRoot)
                if (!$gameName) { $gameName = [System.IO.Path]::GetFileName($dir) }
            }
            if ($gameSrc -in @("Detected", "Shortcut", "Installed", "Custom")) {
                if (Test-RxInv $dir 'dodi') { $gameSrc = "DODI" }
                elseif (Test-RxInv $dir 'fitgirl') { $gameSrc = "FitGirl" }
                elseif (Test-RxInv $dir 'epic games') { $gameSrc = "Epic" }
                elseif (Test-RxInv $dir 'xboxgames') { $gameSrc = "Xbox" }
                elseif (Test-RxInv $dir 'gog') { $gameSrc = "GOG" }
                elseif (Test-RxInv $dir 'steamapps') { $gameSrc = "Steam" }
                elseif (Test-RxInv $dir 'downloads') { $gameSrc = "Downloads" }
            }

            $layoutTag = if ([System.IO.File]::Exists((Join-Path $dir "amd_fidelityfx_upscaler_dx12.dll"))) { "Modular" }
                         elseif ([System.IO.File]::Exists((Join-Path $dir "amd_fidelityfx_dx12.dll"))) { "Monolithic" }
                         else { "Loader" }
            $isInstalled = (Test-IsOurSrWrapper (Join-Path $dir "amd_fidelityfx_upscaler_dx12.dll")) -or
                           (Test-IsOurSrWrapper (Join-Path $dir "amd_fidelityfx_dx12.dll"))
            $rawFound.Add([pscustomobject]@{ Name = $gameName; Source = $gameSrc; Layout = $layoutTag; Dir = $dir; Installed = $isInstalled; HasLocalExe = $hasLocalExe })
        }
    }
    $found = [System.Collections.Generic.List[object]]::new()
    foreach ($item in $rawFound) {
        if (!$item.HasLocalExe) {
            $par = Normalize-GameDirPath ([System.IO.Path]::GetDirectoryName($item.Dir))
            if ($par -and $seenDirs.Contains($par)) { continue }
        }
        $found.Add([pscustomobject]@{ Name = $item.Name; Source = $item.Source; Layout = $item.Layout; Dir = $item.Dir; Installed = $item.Installed })
    }
    return @($found | Sort-Object -Property @{ Expression = { $_.Installed }; Descending = $true }, @{ Expression = { $_.Name }; Ascending = $true })
}

function Find-TargetDir([string]$Root) {
    if ($ExactDir) { return $Root }
    foreach ($p in @("amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_dx12.dll", "amd_fidelityfx_loader_dx12.dll")) {
        if ([System.IO.File]::Exists((Join-Path $Root $p))) { return $Root }
    }
    # If this folder already contains another FidelityFX DLL (e.g. FG-only), never jump to another/backup folder!
    if ([System.IO.File]::Exists((Join-Path $Root "amd_fidelityfx_framegeneration_dx12.dll"))) { return $Root }
    $rx = '^amd_fidelityfx_(upscaler_|loader_)?dx12\.dll$'
    $hits = @(Find-FsrDllsSafe $Root 7 $rx $true)
    if ($hits.Count -gt 0) { return ([System.IO.Path]::GetDirectoryName([string]$hits[0])) }
    $probe = $Root
    for ($up = 0; $up -lt 2; $up++) {
        $probe = [System.IO.Path]::GetDirectoryName($probe)
        if (!$probe -or $probe.Length -le 4) { break }
        $probeLeaf = [System.IO.Path]::GetFileName($probe)
        if (!$probeLeaf -or (Test-RxInv $probeLeaf $script:LibStopPattern)) { break }
        $upHits = @(Find-FsrDllsSafe $probe 7 $rx $true)
        if ($upHits.Count -gt 0) { return ([System.IO.Path]::GetDirectoryName([string]$upHits[0])) }
    }
    return $Root
}

function Test-DirWritable([string]$Dir) {
    try {
        $p = Join-Path $Dir (".noexcuse_sr_wtest_" + [guid]::NewGuid().ToString("N").Substring(0, 6))
        [System.IO.File]::WriteAllText($p, "ok")
        Remove-Item $p -Force -ErrorAction SilentlyContinue
        return $true
    } catch { return $false }
}

function Move-FileSafe([string]$Src, [string]$Dst) {
    if ([System.IO.File]::Exists($Dst)) { [System.IO.File]::Delete($Dst) }
    [System.IO.File]::Move($Src, $Dst)
}
function Copy-FileSafe([string]$Src, [string]$Dst) {
    [System.IO.File]::Copy($Src, $Dst, $true)
}
function Remove-FileSafe([string]$Path) {
    if ([System.IO.File]::Exists($Path)) { [System.IO.File]::Delete($Path) }
}

# Normalize pre-supplied $GameDir
$PreGameDir = ""
$PreTargetDir = ""
if ($GameDir) {
    $PreGameDir = $GameDir.Trim('"').Trim()
    if ($PreGameDir -and (Test-Path -LiteralPath $PreGameDir -PathType Leaf)) { $PreGameDir = Split-Path $PreGameDir -Parent }
    if ($PreGameDir -and (Test-Path -LiteralPath $PreGameDir -PathType Container)) { $PreGameDir = (Resolve-Path -LiteralPath $PreGameDir).Path }
    else { $PreGameDir = "" }
}

# =====================================================================
# STEP 1/2: Global FSR 4.1.2 Core & 528-Shader Cache (%LOCALAPPDATA%\FSR412_RDNA3_Opt\)
# =====================================================================
if (!$Uninstall) {
    New-Item -ItemType Directory -Force -Path $LocalCache | Out-Null
    if ($PreGameDir) { $PreTargetDir = Find-TargetDir $PreGameDir }

    $coreCache = Join-Path $LocalCache "fsr412_core.dll"
    $binCache  = Join-Path $LocalCache "fsr412_rdna3_opt.bin"
    $verCache  = Join-Path $LocalCache "shader_pack_ver.txt"

    # Migrate legacy named cache files automatically
    if (!(Test-Path $binCache)) {
        foreach ($legBin in @("fsr412_opt_v210_unified.bin", "fsr412_opt_v210_unified_rdna2.bin")) {
            $lb = Join-Path $LocalCache $legBin
            if (Test-Path $lb) { Copy-FileSafe $lb $binCache; break }
        }
    }
    if (!(Test-OfficialFsr412Dll $coreCache)) {
        $existingOrig = Get-ChildItem $LocalCache -Filter "fsr412_orig_*.dll" -ErrorAction SilentlyContinue |
            Where-Object { Test-OfficialFsr412Dll $_.FullName } | Select-Object -First 1
        if ($existingOrig) { Copy-FileSafe $existingOrig.FullName $coreCache }
    }

    $hasCore = Test-OfficialFsr412Dll $coreCache
    # Clean legacy fsr412_orig_*.dll debris safely (never touches fsr412_core.dll)
    foreach ($legOrigFile in @(Get-ChildItem $LocalCache -Filter "fsr412_orig_*.dll" -ErrorAction SilentlyContinue)) {
        if ($hasCore -or !(Test-OfficialFsr412Dll $legOrigFile.FullName)) {
            try {
                Remove-FileSafe $legOrigFile.FullName
                Write-Host "  [CLEANED] Removed legacy cache debris: $($legOrigFile.Name)" -ForegroundColor Gray
            } catch {}
        }
    }

    $isRdna4Gpu = $false
    if (!$Rdna2) {
        try {
            $gpus = Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue
            foreach ($gpu in $gpus) {
                if (($gpu.PNPDeviceID -and $gpu.PNPDeviceID -match '(?i)VEN_1002&DEV_75[5-9][0-9A-F]') -or
                    ($gpu.Name -and $gpu.Name -match '(?i)Radeon.*RX\s*90[0-9]{2}')) {
                    $isRdna4Gpu = $true
                    break
                }
            }
        } catch {}
    }

    $verText = if (Test-Path $verCache) { (Get-Content $verCache -Raw -ErrorAction SilentlyContinue) } else { "" }
    if ($null -eq $verText) { $verText = "" }
    $packFresh = (Test-Path $verCache) -and ($CompatShaderPackVers -contains $verText.Trim())
    $hasPack   = $isRdna4Gpu -or ((Test-Path $binCache) -and ((Get-Item $binCache).Length -gt 1MB) -and $packFresh)
    if ($isRdna4Gpu) {
        if (Test-Path $binCache) {
            try { Remove-FileSafe $binCache } catch {}
        }
        Write-Host "[RDNA 4 NATIVE] Detected AMD RDNA 4 GPU -> Skipping RDNA 2/3 INT8 shader cache (native FP8 WMMA + RCAS active)." -ForegroundColor Green
    }

    Write-Host "[1/2] Checking global FSR 4.1.2 core & 528-shader cache..." -ForegroundColor Cyan

    if (!$hasCore -or !$hasPack) {
        if (!$OfficialDll) {
            $searchCands = [System.Collections.Generic.List[string]]::new()
            $searchCands.Add($coreCache)
            if ($PreTargetDir) {
                $searchCands.Add((Join-Path $PreTargetDir "amd_fidelityfx_upscaler_dx12.dll.old"))
                $searchCands.Add((Join-Path $PreTargetDir "amd_fidelityfx_upscaler_dx12_orig.dll"))
                $searchCands.Add((Join-Path $PreTargetDir "amd_fidelityfx_upscaler_dx12.dll"))
            }
            $searchCands.Add((Join-Path $ScriptDir "amd_fidelityfx_upscaler_dx12.dll.old"))
            $searchCands.Add((Join-Path $ScriptDir "fsr412_core.dll"))
            foreach ($cand in $searchCands) {
                if (Test-OfficialFsr412Dll $cand) { $OfficialDll = $cand; break }
            }
        }
        if (!$OfficialDll) {
            Write-Host "Scanning game libraries for official AMD FSR 4.1.2 (~55 MB) DLL..." -ForegroundColor Cyan
            $OfficialDll = Find-OfficialFsr412InLibraries
        }
        if (!$OfficialDll) {
            if ($NoGui) {
                Write-Host "[AUTO] Official AMD FSR 4.1.2 DLL not found locally — downloading from AMD FidelityFX SDK v2.4.0..." -ForegroundColor Cyan
                $OfficialDll = Download-OfficialFsr412FromSdk
            } else {
                $OfficialDll = Prompt-OfficialFsr412Dll
            }
            if (!$OfficialDll -and $NoGui -and [Environment]::UserInteractive) {
                $OfficialDll = (Read-Host "Enter path to official AMD FSR 4.1.2 (~55 MB) DLL or FidelityFX-SDK .zip").Trim('"').Trim()
            }
        }
        if ($OfficialDll -and ($OfficialDll -match "(?i)\.zip$") -and (Test-Path $OfficialDll -PathType Leaf)) {
            $OfficialDll = Expand-OfficialFsr412FromZip $OfficialDll
        }
        if (!$OfficialDll -or !(Test-OfficialFsr412Dll $OfficialDll)) {
            Write-Host "[CANCELLED] Official AMD FSR 4.1.2.4555 (~55 MB) DLL was not found or selected." -ForegroundColor Red
            exit 1
        }
        if (!$hasCore) {
            Copy-FileSafe $OfficialDll $coreCache
            Write-Host "  Cached global FSR 4.1.2 core: $coreCache" -ForegroundColor Green
            foreach ($legOrigFile in @(Get-ChildItem $LocalCache -Filter "fsr412_orig_*.dll" -ErrorAction SilentlyContinue)) {
                try {
                    Remove-FileSafe $legOrigFile.FullName
                    Write-Host "  [CLEANED] Removed legacy cache debris: $($legOrigFile.Name)" -ForegroundColor Gray
                } catch {}
            }
        }
        if (!$hasPack) {
            if (!$TranspilerExe -or !$ShadersDir) {
                Write-Host "[ERROR] fsr412_transpiler.exe or shaders\prepass_opt.hlsl missing next to installer!" -ForegroundColor Red
                exit 1
            }
            if ($DxcPath -eq "") {
                $dxcCmd = Get-Command dxc.exe -ErrorAction SilentlyContinue
                if (Test-Path "$LocalCache\dxc\bin\x64\dxc.exe") { $DxcPath = "$LocalCache\dxc\bin\x64\dxc.exe" }
                elseif (Test-Path "$FgCache\dxc\bin\x64\dxc.exe") { $DxcPath = "$FgCache\dxc\bin\x64\dxc.exe" }
                elseif ($dxcCmd) { $DxcPath = $dxcCmd.Source }
                else {
                    Write-Host "[DOWNLOADING] Microsoft DirectX Shader Compiler (DXC 1.8.2502)..." -ForegroundColor Cyan
                    $dxcZip = Join-Path $LocalCache "dxc.zip"
                    if (!(Download-SdkFileRobust "https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.8.2502/dxc_2025_02_20.zip" $dxcZip 5MB)) {
                        throw "Failed to download DXC."
                    }
                    Expand-Archive -Path $dxcZip -DestinationPath "$LocalCache\dxc" -Force
                    Remove-Item $dxcZip -Force -ErrorAction SilentlyContinue
                    $DxcPath = "$LocalCache\dxc\bin\x64\dxc.exe"
                }
            }
            if (!(Test-Path $DxcPath)) { throw "dxc.exe not found: $DxcPath" }

            Write-Host "`nCompiling unified shaders locally in parallel (FSR4+ / FSR4- / FSR4- Lite, ~15-30s one-time)..." -ForegroundColor Cyan
            $txArgs = @($coreCache, $binCache, "--turbo", "--dxc", $DxcPath, "--shaders", $ShadersDir)
            if ($Rdna2) { $txArgs += "--rdna2" }
            & $TranspilerExe @txArgs
            if ($LASTEXITCODE -ne 0) { throw "Local shader transpilation failed." }
            Set-Content -Path $verCache -Value $ShaderPackVer -Encoding ASCII
        } elseif (!$isRdna4Gpu) {
            Set-Content -Path $verCache -Value $ShaderPackVer -Encoding ASCII
        }
    }
    if ($isRdna4Gpu) {
        Write-Host "[OK] Global FSR 4.1.2 core ready (RDNA 4 Native FP8 passthrough): $LocalCache" -ForegroundColor Green
    } else {
        Write-Host "[OK] Global FSR 4.1.2 core & 528-shader cache ready: $LocalCache" -ForegroundColor Green
    }
}

# =====================================================================
# STEP 2/2: Auto-Discover / Select Game & Install / Uninstall
# =====================================================================
if ($PreGameDir) {
    $GameDir = $PreGameDir
} else {
    Write-Host ""
    if ($Uninstall) {
        Write-Host "[UNINSTALL] Select a game to remove NoExcuse-SR from:" -ForegroundColor Yellow
        $detectedGames = @(Get-InstalledFsrGames | Where-Object { $_.Installed })
    } else {
        Write-Host "[2/2] Select a game to install NoExcuse-SR into:" -ForegroundColor Cyan
        $detectedGames = @(Get-InstalledFsrGames)
    }
    if ($detectedGames.Count -gt 0 -and [Environment]::UserInteractive -and !$NoGui) {
        Write-Host ""
        for ($gi = 0; $gi -lt $detectedGames.Count; $gi++) {
            $g = $detectedGames[$gi]
            $tag = if ($g.Installed) { if ($Uninstall) { "[INSTALLED]" } else { "[INSTALLED - UPDATE]" } } else { "[READY]" }
            $srcTag = if ($g.Source) { " [$($g.Source) | $($g.Layout)]" } else { " [$($g.Layout)]" }
            Write-Host ("  [{0}] {1}{2}  {3}" -f ($gi + 1), $g.Name, $srcTag, $tag) -ForegroundColor White
            Write-Host ("      {0}" -f $g.Dir) -ForegroundColor DarkGray
        }
        Write-Host "  [E] Browse for another game (Select the game's .EXE file)" -ForegroundColor Cyan
        Write-Host "  [K] Paste a game folder path manually" -ForegroundColor Gray
        if (!$Uninstall) { Write-Host "  [U] Uninstall NoExcuse-SR from a game" -ForegroundColor Yellow }
        $choice = (Read-Host "`nEnter choice (e.g. 1 or E)").Trim()
        if ($choice -match '^\d+$') {
            $idx = [int]$choice - 1
            if ($idx -ge 0 -and $idx -lt $detectedGames.Count) { $GameDir = $detectedGames[$idx].Dir }
        } elseif (!$Uninstall -and ($choice -match '^(?i)u$')) {
            $Uninstall = $true
            $instList = @($detectedGames | Where-Object { $_.Installed })
            if ($instList.Count -gt 0) {
                Write-Host ""
                for ($ui = 0; $ui -lt $instList.Count; $ui++) {
                    Write-Host ("  [{0}] {1} ({2})" -f ($ui + 1), $instList[$ui].Name, $instList[$ui].Dir) -ForegroundColor Yellow
                }
                Write-Host "  [E] Browse for another game (.EXE / folder)" -ForegroundColor Cyan
                $uChoice = (Read-Host "Enter number to uninstall (1-$($instList.Count)) or E").Trim()
                if ($uChoice -match '^\d+$') {
                    $uidx = [int]$uChoice - 1
                    if ($uidx -ge 0 -and $uidx -lt $instList.Count) { $GameDir = $instList[$uidx].Dir }
                } else { $GameDir = Show-GameExeOrFolderPicker }
            } else { $GameDir = Show-GameExeOrFolderPicker }
        } elseif ($choice -match '^(?i)k$') {
            $GameDir = Read-Host "Paste the game folder path"
        } else {
            $GameDir = Show-GameExeOrFolderPicker
        }
    } else {
        $GameDir = Show-GameExeOrFolderPicker
        if (!$GameDir -and $NoGui -and [Environment]::UserInteractive) {
            $GameDir = Read-Host "Paste the game folder path (or drag & drop the folder onto install_game.bat)"
        }
    }
}

$GameDir = $GameDir.Trim('"').Trim()
if ($GameDir -and (Test-Path -LiteralPath $GameDir -PathType Leaf)) { $GameDir = Split-Path $GameDir -Parent }
if (!$GameDir -or !(Test-Path -LiteralPath $GameDir -PathType Container)) {
    Write-Host "[CANCELLED] No valid game folder selected: $GameDir" -ForegroundColor Red
    exit 1
}
$GameDir = (Resolve-Path -LiteralPath $GameDir).Path
$TargetDir = Find-TargetDir $GameDir
if ($TargetDir -ne $GameDir) {
    Write-Host "[DETECTED] Found FidelityFX DLL in subfolder: $TargetDir" -ForegroundColor Cyan
}

# Self-elevate via UAC automatically if target folder requires Administrator rights
if (!(Test-DirWritable $TargetDir)) {
    Write-Host "[PERMISSION] '$TargetDir' requires Administrator rights — requesting Windows UAC elevation..." -ForegroundColor Yellow
    $safeTarget = $TargetDir.TrimEnd('\')
    $elevArgs = @("-NoProfile", "-STA", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"", "-GameDir", "`"$safeTarget`"")
    if ($OfficialDll) { $elevArgs += @("-OfficialDll", "`"$($OfficialDll.TrimEnd('\'))`"") }
    if ($DxcPath)     { $elevArgs += @("-DxcPath", "`"$($DxcPath.TrimEnd('\'))`"") }
    if ($Rdna2)       { $elevArgs += "-Rdna2" }
    if ($Uninstall)   { $elevArgs += "-Uninstall" }
    if ($ExactDir)    { $elevArgs += "-ExactDir" }
    if ($NoGui)       { $elevArgs += "-NoGui" }
    try {
        $p = Start-Process powershell -Verb RunAs -ArgumentList $elevArgs -Wait -PassThru
        exit $p.ExitCode
    } catch {
        Write-Host "[ERROR] Administrator permission denied or cancelled." -ForegroundColor Red
        exit 1
    }
}

if ($Uninstall) {
    Write-Host "Uninstalling NoExcuse-SR from: $TargetDir" -ForegroundColor Yellow
    foreach ($name in @("amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_dx12.dll")) {
        $cur  = Join-Path $TargetDir $name
        $old  = "$cur.old"
        $bak  = "$cur.bak"
        $orig = Join-Path $TargetDir ($name -replace '\.dll$', '_orig.dll')
        if ([System.IO.File]::Exists($cur) -and (Test-IsOurSrWrapper $cur)) {
            if ([System.IO.File]::Exists($old) -and !(Test-IsOurSrWrapper $old)) {
                Move-FileSafe $old $cur
                Remove-FileSafe $orig; Remove-FileSafe $bak
                Write-Host "  [RESTORED] $name <- $name.old" -ForegroundColor Green
            } elseif ([System.IO.File]::Exists($bak) -and !(Test-IsOurSrWrapper $bak)) {
                Move-FileSafe $bak $cur
                Remove-FileSafe $orig; Remove-FileSafe $old
                Write-Host "  [RESTORED] $name <- $name.bak" -ForegroundColor Green
            } elseif ([System.IO.File]::Exists($orig) -and !(Test-IsOurSrWrapper $orig)) {
                Move-FileSafe $orig $cur
                Remove-FileSafe $old; Remove-FileSafe $bak
                Write-Host "  [RESTORED] $name <- $([IO.Path]::GetFileName($orig))" -ForegroundColor Green
            } else {
                if ([System.IO.File]::Exists($old) -and (Test-IsOurSrWrapper $old)) { Remove-FileSafe $old }
                Remove-FileSafe $cur
                Write-Host "  [REMOVED] $name (NoExcuse-SR proxy)" -ForegroundColor Green
            }
        }
    }
    $localBin = Join-Path $TargetDir "fsr412_rdna3_opt.bin"
    if ([System.IO.File]::Exists($localBin)) {
        Remove-FileSafe $localBin
        Write-Host "  [REMOVED] fsr412_rdna3_opt.bin (stale local cache)" -ForegroundColor Gray
    }
    Write-Host "Uninstall complete!" -ForegroundColor Green
    exit 0
}

$upDll     = Join-Path $TargetDir "amd_fidelityfx_upscaler_dx12.dll"
$monoDll   = Join-Path $TargetDir "amd_fidelityfx_dx12.dll"
$loaderDll = Join-Path $TargetDir "amd_fidelityfx_loader_dx12.dll"

# Clean stale per-game .bin copy (global cache %LOCALAPPDATA%\FSR412_RDNA3_Opt\fsr412_rdna3_opt.bin is now shared!)
$localBin = Join-Path $TargetDir "fsr412_rdna3_opt.bin"
if ([System.IO.File]::Exists($localBin)) {
    Remove-FileSafe $localBin
    Write-Host "  [CLEANED] Removed redundant in-folder fsr412_rdna3_opt.bin (using global cache!)" -ForegroundColor Gray
}

$installedTarget = ""
if ([System.IO.File]::Exists($upDll)) {
    $isUpgrade = Test-IsOurSrWrapper $upDll
    $fvi = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($upDll)
    if ($isUpgrade) {
        Write-Host "[UPDATE: MODULAR UPSCALER DLL] Existing NoExcuse-SR found -> clean in-place update (.dll.old preserved!)" -ForegroundColor Cyan
    } else {
        Write-Host "[MODE 1: MODULAR UPSCALER DLL] Found: amd_fidelityfx_upscaler_dx12.dll (Version: $($fvi.FileVersion))" -ForegroundColor Cyan
        $bak = "$upDll.old"
        if (![System.IO.File]::Exists($bak)) {
            Move-FileSafe $upDll $bak
            Write-Host "  Backed up: amd_fidelityfx_upscaler_dx12.dll -> .dll.old" -ForegroundColor Gray
        }
    }
    if ([System.IO.File]::Exists("$upDll.old") -and (Test-IsOurSrWrapper "$upDll.old")) {
        Remove-FileSafe "$upDll.old"
        Write-Host "  [CLEANED] Removed corrupted NoExcuse-SR wrapper backup (.dll.old) to prevent double-wrapping!" -ForegroundColor Yellow
    }
    # Clean legacy *_orig.dll duplicate if we already have global fsr412_core.dll and .dll.old backup
    $legOrig = Join-Path $TargetDir "amd_fidelityfx_upscaler_dx12_orig.dll"
    if ([System.IO.File]::Exists($legOrig) -and [System.IO.File]::Exists("$upDll.old")) {
        Remove-FileSafe $legOrig
        Write-Host "  [CLEANED] Removed redundant amd_fidelityfx_upscaler_dx12_orig.dll (using global fsr412_core.dll!)" -ForegroundColor Gray
    }
    Copy-FileSafe $ProxyDll $upDll
    $installedTarget = $upDll
    if (!$isUpgrade -and $fvi.FileVersion -notlike "4.1.2.*") {
        Write-Host "  Note: Game shipped FSR $($fvi.FileVersion) -> Automatically upgrading to global FSR 4.1.2 (fsr412_core.dll)!" -ForegroundColor Green
    }
} elseif ([System.IO.File]::Exists($monoDll)) {
    $isSrUpgrade = Test-IsOurSrWrapper $monoDll
    $isLegacyFg  = Test-IsNoExcuseFgWrapper $monoDll
    if ($isLegacyFg) {
        Write-Host "[WARN] amd_fidelityfx_dx12.dll is an older legacy NoExcuse-FG wrapper!" -ForegroundColor Yellow
        if ([System.IO.File]::Exists("$monoDll.old")) {
            Write-Host "  Preserving original amd_fidelityfx_dx12.dll.old and upgrading amd_fidelityfx_dx12.dll to NoExcuse-SR." -ForegroundColor Yellow
            Write-Host "  Re-run NoExcuse-FG install_game.bat afterwards so NoExcuse-FG installs in Zero-Touch mode (version.dll/dxgi.dll)!" -ForegroundColor Cyan
        } else {
            Write-Host "[ERROR] No amd_fidelityfx_dx12.dll.old backup found! Verify Game Files first or uninstall legacy NoExcuse-FG." -ForegroundColor Red
            exit 1
        }
    } elseif ($isSrUpgrade) {
        Write-Host "[UPDATE: MONOLITHIC SINGLE DLL] Existing NoExcuse-SR found in amd_fidelityfx_dx12.dll -> clean in-place update!" -ForegroundColor Cyan
    } else {
        $fvi = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($monoDll)
        Write-Host "[MODE 2: MONOLITHIC SINGLE DLL] Found: amd_fidelityfx_dx12.dll (Version: $($fvi.FileVersion))" -ForegroundColor Cyan
        $bak = "$monoDll.old"
        if (![System.IO.File]::Exists($bak)) {
            Move-FileSafe $monoDll $bak
            Write-Host "  Backed up: amd_fidelityfx_dx12.dll -> amd_fidelityfx_dx12.dll.old" -ForegroundColor Gray
        }
    }
    Copy-FileSafe $ProxyDll $monoDll
    $installedTarget = $monoDll
    Write-Host "  Upscaler (0x0001) : Routed to global FSR 4.1.2 (FSR4+ / FSR4-)!" -ForegroundColor Green
    Write-Host "  FG / Other Effects: Forwarded to amd_fidelityfx_dx12.dll.old (and compatible with NoExcuse-FG Zero-Touch!)" -ForegroundColor Green
} elseif ([System.IO.File]::Exists($loaderDll)) {
    Write-Host "[MODE 3: FFX LOADER] Found: amd_fidelityfx_loader_dx12.dll (no separate upscaler DLL)" -ForegroundColor Cyan
    Copy-FileSafe $ProxyDll $upDll
    $installedTarget = $upDll
    Write-Host "  Added: amd_fidelityfx_upscaler_dx12.dll (auto-loaded by FFX Loader!)" -ForegroundColor Green
} else {
    Write-Host "[WARNING] No FidelityFX DX12 DLL (upscaler / monolithic / loader) found in: $TargetDir" -ForegroundColor Yellow
    Write-Host "  Make sure you selected the game's binary folder or .EXE (e.g. bin64, bin\x64, Binaries\Win64)." -ForegroundColor Yellow
    exit 1
}

Write-Host ""
Write-Host "INSTALL SUCCEEDED!" -ForegroundColor Green
Write-Host "  Proxy Installed : $installedTarget" -ForegroundColor Green
Write-Host "  Global Core     : $(Join-Path $LocalCache 'fsr412_core.dll')" -ForegroundColor Green
Write-Host "  Global Shaders  : $(Join-Path $LocalCache 'fsr412_rdna3_opt.bin') ($ShaderPackVer)" -ForegroundColor Green
Write-Host "  In-Game Menu    : HOME key (live FSR4+ <-> FSR4-; auto-merges into NoExcuse-FG menu when installed)" -ForegroundColor Cyan
Write-Host "  Runtime Log     : $(Join-Path $TargetDir 'fsr412_rdna3_opt.log') (fallback: $(Join-Path $LocalCache 'fsr412_rdna3_opt.log'))" -ForegroundColor Gray
Write-Host "  To Uninstall    : uninstall_game.bat `"$TargetDir`"" -ForegroundColor Gray
