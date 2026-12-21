# NoExcuse-SR __TAG__ — OptiScaler Plugin SDK v3, Double-Wrap Guard & Per-Game Logging

> [!NOTE]
> **Stability & Integration Release (__TAG__ vs v2.2.0):** Reuses the existing `v2.2.0` unified **528-shader** cache immediately with zero recompilation wait (`$ShaderPackVer = "v2.2.0"`).

## What's New in __TAG__ (vs v2.2.0)

### 1. OptiScaler Plugin SDK v3 Tab (`src/optiscaler_plugin.h`, `src/proxy_dll.cpp`, `src/proxy_dll.def`)
- Exports `OptiPluginInit` to register the live **`PLUGINS → NoExcuse-SR`** tab inside OptiScaler v10+ with real-time `FSR4+ / FSR4- / FSR4- Lite` and `RCAS` sharpness controls.
- Standalone overlay checks `m_externalHost` alongside `isNoExcuseFgHostPresent()` so OptiScaler / NoExcuse-FG remains the sole menu host with zero UI overlap.

### 2. Double-Wrap Prevention (Runtime + Installer)
- **Runtime PE64 Validator (`src/proxy_dll.cpp`):** `inspectCoreDllCandidate()` / `tryLoadValidatedCoreDll()` rejects non-PE files, oversized packed `.rsrc` (`>10 MB`), missing FFX exports, `NoExcuseSR_*`/`NoExcuseFG_*`/`OptiPluginInit` exports, and wrapper markers before `LoadLibraryW`, falling back cleanly to `%LOCALAPPDATA%\FSR412_RDNA3_Opt\fsr412_core.dll`.
- **Installer (`scripts/install_game.ps1`):** Fixes the 10–65 MiB blind spot in `Test-IsOurSrWrapper`, requires valid AMD Authenticode signatures in `Test-OfficialFsr412Dll`, self-heals wrapper `.old` backups on install, fixes missing `shader_pack_ver.txt` freshness checks, and safely cleans legacy `fsr412_orig_*.dll` debris.

### 3. Per-Game Log Contract, INI Race Fix & Overlay Polish
- **Per-Game SR Log:** Writes primary log to `<selfDir>\fsr412_rdna3_opt.log` (with fallback to `%LOCALAPPDATA%\FSR412_RDNA3_Opt\fsr412_rdna3_opt.log`) including timestamp, PID, and full `.exe` path header.
- **Coalescing Atomic INI Writer:** Replaces per-toggle detached `CreateThread` writes with a single mutex-guarded worker reading current atomic `g_srMode` / `g_srSharpness` so the last state always wins (`Mode = FSR4+ | FSR4- | FSR4- Lite`, `Sharpness = Auto | 0.00..1.00`).
- **Fixes:** Logs Mode 2 correctly as `"FSR4- Lite"`, walks the full `pNext` chain for RCAS override (RAII splice-restore), adds `'3'` hotkey for `FSR4- Lite`, and reads `%LOCALAPPDATA%\NoExcuseLauncher\theme_sync.ini` palette in the standalone overlay.

---

> [!CAUTION]
> **Single-Player Games Only:** Do not use NoExcuse-SR in online or multiplayer games protected by Anti-Cheat (EAC, BattlEye, Ricochet, Vanguard, VAC, etc.).

> [!IMPORTANT]
> **Zero Proprietary AMD Blobs:** This release archive contains only local build/install tools and the lock-free proxy DLL; shaders are generated locally on first install.
