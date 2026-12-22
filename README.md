# NoExcuse-SR v2.2.2

> **NoExcuse Ecosystem:** [NoExcuse Launcher](https://github.com/versodv/noexcuse-launcher) · [NoExcuse-FG (2×–6× Frame Gen)](https://github.com/versodv/noexcuse-fg) · **NoExcuse-SR (FSR4+ / FSR4-)** · [Troubleshooting & FAQ](https://github.com/versodv/noexcuse-launcher/blob/main/docs/TROUBLESHOOTING.md)

**Faster, Cleaner FSR 4 Super Resolution for AMD RDNA 3 & RDNA 2 — Plus Native FSR 4.1.2 Upgrade & Live RCAS on RDNA 4**

[![Latest Release](https://img.shields.io/github/v/release/versodv/noexcuse-sr?label=Release&color=ff429e)](https://github.com/versodv/noexcuse-sr/releases/latest)
[![License: Source-Available](https://img.shields.io/badge/License-Source--Available%20(All%20Rights%20Reserved)-orange.svg)](LICENSE)
[![NoExcuse-FG Compatible](https://img.shields.io/badge/NoExcuse--FG-v1.5.7.7%2B%20ABI%20v1%20Menu-00d4ff)](https://github.com/versodv/noexcuse-fg)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Support-FFDD00?logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/umutcancil)

> [!IMPORTANT]
> **License (Source-Available — All Rights Reserved):** Building from source for your own **personal use is allowed**. Redistributing the source code, modified versions, or compiled binaries is **prohibited**. See [LICENSE](LICENSE) for full terms.

**NoExcuse-SR** is a drop-in DirectX 12 FidelityFX upscaler mod that brings **3 live Super Resolution modes** (`FSR4+`, `FSR4-`, and `FSR4- Lite`) and live pre-HUD **RCAS Sharpness** control to AMD **RDNA 3 (RX 7000)** and **RDNA 2 (RX 6000)** GPUs — with no game restarts and zero proprietary AMD files distributed. On **RDNA 4 (RX 9000)**, it automatically runs in **Native FP8 passthrough mode** so you still get Monolithic FSR 3.1 → FSR 4.1.2 upgrades and live RCAS sharpening.

> [!NOTE]
> **What's New in [`v2.2.2`](https://github.com/versodv/noexcuse-sr/releases/tag/v2.2.2):**
> - **RDNA 4 Native FP8 Passthrough Guard (#1):** Fixes half-black rendering on RX 9060 / 9070 / 9070 XT GPUs by skipping RDNA 2/3 INT8 shader patching automatically while keeping Monolithic FSR 4.1.2 upgrade and live RCAS active.
> - **Includes everything from `v2.2.1`:** Native **OptiScaler v10+** plugin tab (`PLUGINS → NoExcuse-SR`), double-wrap prevention, and per-game `fsr412_rdna3_opt.log`.

> [!CAUTION]
> **Single-Player Games Only:** Do not use NoExcuse-SR in online or multiplayer games protected by Anti-Cheat (EAC, BattlEye, Ricochet, Vanguard, VAC, etc.), as DLL proxies and runtime hooks can trigger an account ban.

---

## Supported Games & Requirements

- **DirectX 12 + Native FSR 3.1+ Upscaler:** Standalone mode requires a **DX12** game shipping AMD's FidelityFX DX12 API (`amd_fidelityfx_upscaler_dx12.dll`, `amd_fidelityfx_dx12.dll`, or `amd_fidelityfx_loader_dx12.dll`).
- **Enable FSR Upscaling In-Game:** Turn on **FSR** in the game's graphics settings so the FidelityFX DX12 upscaler pipeline is active.
- **DLSS-Only / Legacy FSR 3.0 Games:** Games without native FSR 3.1+ support require **DX12** and **OptiScaler** (NoExcuse-SR integrates natively as an OptiScaler v10+ plugin tab).
- **Zero Proprietary AMD Blobs:** You provide your own official AMD FSR `4.1.2.4555` DLL (the installer finds it automatically or helps download the official AMD FidelityFX SDK v2.4.0).

---

## Quick Install (3 Steps)

1. **Download & Extract:** Grab **`noexcuse-sr-v2.2.2-release.zip`** from [Releases](https://github.com/versodv/noexcuse-sr/releases/latest) and extract it to a folder.
2. **Run `install_game.bat`:** Double-click **`install_game.bat`** (or drag your game folder onto it):
   - **First-time PC setup (automatic):** Locates your official AMD FSR `4.1.2.4555` DLL and builds the shared shader cache once on RDNA 3 / RDNA 2 (~15–30s; skipped automatically on RDNA 4).
   - **Game setup:** Picks your game from Steam, Epic, GOG, Xbox, EA, Ubisoft, or any custom folder. Original files are safely backed up and can be restored anytime with `uninstall_game.bat`.
3. **Play:** Launch your game, enable **FSR** in graphics settings, and press **`Home`** to switch modes and adjust **RCAS Sharpness** live!

---

## Live In-Game Modes (`[Home]` — No Restart)

Switch between all three modes live on **RDNA 3 & RDNA 2** (measured on RX 7800 XT vs stock AMD FSR 4.1.2):

| Mode | Best For | 1440p Quality (RX 7800 XT) | 4K Performance (RX 7800 XT) |
| :--- | :--- | :---: | :---: |
| **`FSR4+`** *(Default)* | Best image quality — higher fidelity than stock FSR 4-i8 + lower GPU time | **−14.0% GPU time** (`1.16×`) | **−19.7% GPU time** (`1.25×`) |
| **`FSR4-`** | Balanced performance boost with flat frametimes and anti-shimmer stability | **−36.8% GPU time** (`1.58×`) | **−40.5% GPU time** (`1.68×`) |
| **`FSR4- Lite`** | Maximum FPS gain with flat frametimes | **−48.6% GPU time** (`1.95×`) | **−52.6% GPU time** (`2.11×`) |

*(Note: `FSR4-` and `FSR4- Lite` trade some image fidelity for higher performance. On **RDNA 4**, native hardware FP8 runs directly and only **RCAS** is shown.)*

---

## Key Features

- **Unified `[Home]` Menu with [NoExcuse-FG](https://github.com/versodv/noexcuse-fg):** Automatically integrates `SR Mode` (`FSR4+` / `FSR4-` / `FSR4- Lite`) and `RCAS` sharpness right inside NoExcuse-FG's `[Home]` overlay when both are installed.
- **Native OptiScaler v10+ Plugin:** Registers a `PLUGINS → NoExcuse-SR` tab directly inside OptiScaler's menu with zero UI overlap.
- **Standalone Mode:** Works completely standalone with a clean `[Home]` menu (settings persist in `noexcuse_sr.ini`).
- **Live Pre-HUD RCAS Sharpness:** Override game sharpening (`Auto`, `Off`, or `10%–100%`) live without restarting.
- **Modular & Monolithic Games:** Supports both `amd_fidelityfx_upscaler_dx12.dll` and single-DLL `amd_fidelityfx_dx12.dll` games (upgrading FSR 3.1 upscaling to FSR 4.1.2 while preserving FG/other effects).

---

## Hardware Support

- **RDNA 4 (`RX 9000`):** Completely safe to install automatically (including via [NoExcuse Launcher](https://github.com/versodv/noexcuse-launcher)) — automatically engages **Native FP8 passthrough** (zero RDNA 2/3 shader patching or shader compilation) while upgrading **FSR 3.1 → FSR 4.1.2** and enabling live **RCAS** sharpness control. *(`FSR4-` / `FSR4- Lite` modes are RDNA 2/3-only and automatically hidden on RDNA 4.)*
- **RDNA 3 (`RX 7000` / `780M` / `890M`):** Full `FSR4+` / `FSR4-` / `FSR4- Lite` + live RCAS; verified on RX 7800 XT.
- **RDNA 2 (`RX 6000` / `680M`):** Full `FSR4+` / `FSR4-` / `FSR4- Lite` + live RCAS implemented and dispatch-layout verified; community RX 6000 benchmarks and reports are welcome.

---

## For Developers & Technical Deep-Dive

Want to inspect the shader architecture, GPTQ calibration, PSNR / shimmer benchmarks, or compile from source?

- **Architecture, Benchmarks & Build Guide:** [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- **Full Release Notes & SHA-256 Checksums:** [GitHub Releases](https://github.com/versodv/noexcuse-sr/releases)

---

## Disclaimer & License

This project is an independent **source-available** project governed by its **[All Rights Reserved License](LICENSE)** (personal local builds permitted; redistribution or commercial use prohibited without written permission from `versodv`) and has **no affiliation with or endorsement from AMD**. You must provide your own copy of the official AMD FSR DLLs.
