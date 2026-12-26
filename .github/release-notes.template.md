# NoExcuse-SR __TAG__ — Windows 10 Compatibility, RDNA 2/3 APU Fix & 12 Synced Themes

> [!NOTE]
> **Zero Recompile Upgrade:** On RDNA 2 & RDNA 3, existing `v2.2.0+` unified **528-shader** caches are reused immediately with no recompilation wait. On **RDNA 4 (`RX 9000`)**, Native FP8 passthrough runs automatically with no shader build needed.

## What's New in __TAG__

- **Windows 10 Shader Build Fix ([#3](https://github.com/versodv/noexcuse-sr/issues/3)):** Added an offline SM 6.6 capture shim in the transpiler so first-time shader cache generation succeeds cleanly on Windows 10 inbox D3D12 runtimes.
- **AMD RDNA 2 / RDNA 3 APU Compatibility:** Added a Navi 2 compatibility shim for `fsr412_core.dll`, fixing initialization on RDNA 2/3 integrated GPUs (e.g. `680M`, `780M`, `890M`).
- **12 Launcher-Synced Overlay Themes:** Expanded standalone `[Home]` menu themes to **12** to match NoExcuse Launcher and NoExcuse-FG.
- **Safer Exact-Directory Installer:** Hardened `install_game.ps1` (`-ExactDir` + `_disabled*` / library-root guards) so automated and Launcher installs never spill into backup or sibling folders.

## Included Core Features
- **3 Live Super Resolution Modes (RDNA 3 & 2):** Instant `[Home]` switching between **`FSR4+`**, **`FSR4-`**, and **`FSR4- Lite`** with live pre-HUD **RCAS Sharpness** and zero game restarts.
- **RDNA 4 Native FP8 Passthrough:** Safely upgrades monolithic FSR 3.1 games to **FSR 4.1.2** and enables live RCAS on RX 9000 GPUs without patching FP8 shaders.
- **Unified Menu & OptiScaler v10+ Plugin:** Integrates directly into NoExcuse-FG's `[Home]` overlay and OptiScaler's `PLUGINS → NoExcuse-SR` tab.

---

> [!CAUTION]
> **Single-Player Games Only:** Do not use NoExcuse-SR in online or multiplayer games protected by Anti-Cheat (EAC, BattlEye, Ricochet, Vanguard, VAC, etc.).

> [!IMPORTANT]
> **Zero Proprietary AMD Blobs:** This release archive contains only local build/install tools and the proxy DLL; shaders are generated locally on your PC from your own official AMD FSR 4.1.2 DLL (RDNA 2 & RDNA 3 only).
