# NoExcuse-SR __TAG__ — Safe Exact-Directory Installer & `_disabled*` Folder Guard

> [!NOTE]
> **Hotfix Release (__TAG__ vs v2.2.2):** Hardens `install_game.ps1` so automated/Launcher installs can never spill into `_disabled*`, backup, or sibling library folders. On RDNA 2 & RDNA 3, reuses the existing `v2.2.0` unified **528-shader** cache immediately with zero recompilation wait (`$ShaderPackVer = "v2.2.0"`).

## What's New in __TAG__ (vs v2.2.2)

### 1. Safe `Find-TargetDir` & `-ExactDir` Installer Guard (`scripts/install_game.ps1`)
- Added `-ExactDir` switch (passed automatically by NoExcuse Launcher v1.2.4+) to lock installs strictly to the selected DLL directory.
- Added `$script:LibStopPattern` boundary check (`common`, `steamapps`, `Games`, `Epic Games`, etc.) so parent-directory probing never crosses into a shared library root or sibling folders.
- Added `_disabled*`, `disabled_*`, and `*_disabled_*` to excluded/pruned scan paths, and prevented jumping out of a directory that already contains `amd_fidelityfx_framegeneration_dx12.dll`.

### 2. Includes Everything from `v2.2.2`
- RDNA 4 (RX 9000) native FP8 passthrough guard + Monolithic FSR 3.1 → FSR 4.1.2 upgrade & live pre-HUD RCAS Sharpness.
- OptiScaler Plugin SDK v3 native `PLUGINS → NoExcuse-SR` tab (`OptiPluginInit`).
- Runtime PE64 + installer double-wrap prevention, per-game `fsr412_rdna3_opt.log`, and coalescing atomic INI writer.

---

> [!CAUTION]
> **Single-Player Games Only:** Do not use NoExcuse-SR in online or multiplayer games protected by Anti-Cheat (EAC, BattlEye, Ricochet, Vanguard, VAC, etc.).

> [!IMPORTANT]
> **Zero Proprietary AMD Blobs:** This release archive contains only local build/install tools and the lock-free proxy DLL; shaders are generated locally on first install (RDNA 2 & RDNA 3 only).
