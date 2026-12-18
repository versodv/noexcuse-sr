# NoExcuse-SR __TAG__ — Lock-Free `FSR4+`/`FSR4-` Switching, Monolithic Single-DLL Support & Universal 1-Click Installer

NoExcuse-SR __TAG__ fixes live `FSR4+` ↔ `FSR4-` switching under AMD dynamic CommandList vtable resets, adds **Monolithic single-DLL (`amd_fidelityfx_dx12.dll`)** support so legacy FSR 3.1 single-DLL games upgrade cleanly to FSR 4.1.2 without losing Frame Generation, and brings NoExcuse-FG's universal auto-discovery installer, shared `%LOCALAPPDATA%` cache, and 1-click `uninstall_game.bat` to NoExcuse-SR.

> [!CAUTION]
> **Single-Player Games Only:** Do not use NoExcuse-SR in online or multiplayer games protected by Anti-Cheat (EAC, BattlEye, Ricochet, Vanguard, VAC, etc.).

> [!IMPORTANT]
> **Zero Proprietary AMD Blobs:** This release archive contains only local build/install tools and the lock-free proxy DLL. On first run, `install_game.bat` locates your official AMD FSR `4.1.2.4555` DLL (or downloads the official AMD FidelityFX SDK v2.4.0 with 1 click) and compiles all 384 unified shaders (192 `FSR4+` + 192 `FSR4-`) locally once into `%LOCALAPPDATA%\FSR412_RDNA3_Opt\`.

> [!NOTE]
> **Upgrading from v2.1.0:** Existing `v2.1.0` 384-shader caches are 100% compatible and reused automatically with zero shader recompilation wait. For unified `[Home]` menu support on Monolithic single-DLL games, pair with [NoExcuse-FG v1.5.7.4+](https://github.com/versodv/noexcuse-fg/releases/latest).

---

## What's New in __TAG__ (vs v2.1.0)

### 1. Lock-Free `FSR4+` ↔ `FSR4-` Switching & Dynamic CommandList Vtable Safety (`src/proxy_dll.cpp`)
- **Zero-Mutex CommandList Hook (`hkClDispatch` / `hkClSetPSO`):** Replaced the per-dispatch mutex lookup with a lock-free live-slot-checked hook (`g_primOrigClDispatch/SetPSO` + `g_clVtOverrides` + `g_hookedClVts`). Automatically re-hooks if `amdxc64.dll` resets CommandList vtables mid-session while never double-hooking over `NoExcuse-FG`, Steam, or RTSS.
- **Relaxed `FSR4-` Activation Guard & Accurate Diagnostics:** Fixed the `FSR4-` activation guard (`nSwaps > 0`), fixed startup/lazy-init logs so `activeMode=FSR4+` / `FSR4-` and `backend=Unified-DP4A+FP16(RDNA2/3)` are always accurately reported, and ensured logs always write cleanly to `%LOCALAPPDATA%\FSR412_RDNA3_Opt\fsr412_rdna3_opt.log` even when the game lives in protected `Program Files`.

### 2. Monolithic Single-DLL (`amd_fidelityfx_dx12.dll`) Support & Shared Global Cache
- **Seamless Single-DLL Upgrade (`amd_fidelityfx_dx12.dll`):** Automatically detects when deployed as `amd_fidelityfx_dx12.dll`, routes Upscaler (`0x0001xxxx`) queries/contexts/dispatches to FSR 4.1.2 (stripping legacy `FFX_API_DESC_TYPE_OVERRIDE_VERSION` nodes), and transparently forwards Frame Generation / SwapChain / Denoiser (`0x0002xxxx` / `0x0003xxxx`) to `amd_fidelityfx_dx12.dll.old`.
- **Shared `%LOCALAPPDATA%\FSR412_RDNA3_Opt\` Cache:** Stores `fsr412_core.dll` and `fsr412_rdna3_opt.bin` once per PC — zero 70 MB duplication in every game folder.
- **Embedded Version Metadata (`src/version.rc`):** Stamped `FileVersion=4.1.2.4555`, `ProductName="NoExcuse-SR (noexcuse-sr)"`, `ProductVersion=2.1.1` so game engines and installers cleanly identify the proxy.

### 3. Universal 1-Click Installer & Uninstaller (`install_game.bat`, `install_game.ps1`, `uninstall_game.bat`)
- **9-Source Automatic Game Discovery:** Scans Steam, Epic, GOG, Xbox, EA, Ubisoft, Battle.net, Riot, and common install folders (with strict exclusions) and supports drag-and-drop or manual paths.
- **Automatic UAC Elevation & 1-Click Official SDK Setup:** Self-elevates for `Program Files`, reuses `dxc.exe` from `%LOCALAPPDATA%\RDNA3-MLFG\dxc` when present, supports **Modular**, **Monolithic**, and **FFX Loader** layouts, and includes `uninstall_game.bat` to restore original backups cleanly.

---

## Verification Summary (__TAG__, Live RX 7800 XT)

| Verification Suite | Scope | Result |
| :--- | :--- | :--- |
| Modular Live Switching (`1440p Quality`) | `FSR4+` (`1.398 ms`) → `FSR4-` (`1.040 ms`) → post-CL-vtable-reset (`1.037 ms`, `re-hooked=1`) → `FSR4+` (`1.416 ms`), `devRem=0x00000000` | **PASS** |
| Monolithic Single-DLL Routing (`amd_fidelityfx_dx12.dll`) | Upscaler `GetVersions` → `4.1.2`, FG `GetVersions` → `1.1.0` preserved, `FSR4-` (`1.027 ms`), post-reset (`1.033 ms`), `FSR4+` (`1.420 ms`), `devRem=0x00000000` | **PASS** |
| All-Flags & 16-Frame Static TAA (`1516×852 → 2560×1440`) | 11 flag combos (`0 NaN/Inf`); 16-frame static diagonal sword vs 4×4 SSAA GT: `FSR4+` `38.40 dB` vs Stock 4.1.2 `36.76 dB` (**+1.64 dB**) | **PASS** |
| Binary Dependency & Version Audit | `objdump -p` zero-MinGW audit (3/3 binaries) + `FileVersion=4.1.2.4555` / `ProductVersion=2.1.1` | **AUDIT PASS** |

---

## Quick Install & Upgrading
1. Extract `__ZIPNAME__` to any folder.
2. Double-click `install_game.bat` (or drag your game folder onto it) and select your game from the detected list.
   - To pair with Frame Generation in one unified `[Home]` menu (both Modular and Monolithic games), install [NoExcuse-FG v1.5.7.4+](https://github.com/versodv/noexcuse-fg/releases/latest) in the same folder.
   - Use `uninstall_game.bat` anytime to restore original game files.
3. Launch the game and press `Home` to switch between `FSR4+` and `FSR4-` live.

---

## Checksums (`SHA-256`) & VirusTotal
- `__ZIPNAME__`: `__ZIPHASH__`
- `amd_fidelityfx_upscaler_dx12.dll`: `__DLLHASH__`
- VirusTotal (`__ZIPNAME__`): https://www.virustotal.com/gui/file/__ZIPHASH__
- VirusTotal (`amd_fidelityfx_upscaler_dx12.dll`): https://www.virustotal.com/gui/file/__DLLHASH__
