# NoExcuse-SR

> **NoExcuse Ecosystem:** [NoExcuse Launcher](https://github.com/versodv/noexcuse-launcher) · [NoExcuse-FG (Auto / 2×–6× Frame Gen)](https://github.com/versodv/noexcuse-fg) · **NoExcuse-SR (FSR4+ / FSR4−)** · [NoExcuse-QC (QueueCut)](https://github.com/versodv/NoExcuse-QC) · [Troubleshooting & FAQ](https://github.com/versodv/noexcuse-launcher/blob/main/docs/TROUBLESHOOTING.md)

**Faster, Cleaner FSR 4 Super Resolution for AMD RDNA 3 & RDNA 2**

[![Latest Release](https://img.shields.io/github/v/release/versodv/noexcuse-sr?label=Latest%20Release&color=ff429e)](https://github.com/versodv/noexcuse-sr/releases/latest)
[![License: Source-Available](https://img.shields.io/badge/License-Source--Available%20(All%20Rights%20Reserved)-orange.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/Platform-Windows%2010%2F11%20DX12-0078D6)](README.md)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Support-FFDD00?logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/umutcancil)

> [!IMPORTANT]
> **License (Source-Available — All Rights Reserved):** Building from source for your own **personal use is allowed**. Redistributing the source code, modified versions, or compiled binaries is **prohibited**. See [LICENSE](LICENSE) for full terms.

**NoExcuse-SR** is a drop-in DirectX 12 FidelityFX upscaler mod that brings **3 live Super Resolution modes** (`FSR4+`, `FSR4-`, and `FSR4- Lite`) and live pre-HUD **RCAS Sharpness** control to AMD **RDNA 3 (RX 7000 & APUs)** and **RDNA 2 (RX 6000 & APUs)** GPUs on Windows 10 & 11 — with instant in-game switching and zero proprietary AMD files distributed.

> [!WARNING]
> **AMD RDNA 4 (`RX 9000`) Users — Not Recommended:** RX 9000 GPUs already have native hardware FSR 4 via AMD Adrenalin, and users have reported compatibility issues with NoExcuse-SR on RDNA 4. If you have an **RX 9060 / 9070 / 9070 XT**, we recommend **not installing NoExcuse-SR** and using only **[NoExcuse-FG](https://github.com/versodv/noexcuse-fg)** alongside the game's stock upscaler / Adrenalin FSR 4.

> [!TIP]
> **Always up to date:** See the latest changelog, fixes, and downloads on the **[Latest Release](https://github.com/versodv/noexcuse-sr/releases/latest)** page — or install & update all games in one click with **[NoExcuse Launcher](https://github.com/versodv/noexcuse-launcher)**.

> [!CAUTION]
> **Single-Player Games Only:** Do not use NoExcuse-SR in online or multiplayer games protected by Anti-Cheat (EAC, BattlEye, Ricochet, Vanguard, VAC, etc.), as DLL proxies and runtime hooks can trigger an account ban.

---

## Quick Install

### Option A — Recommended: [NoExcuse Launcher](https://github.com/versodv/noexcuse-launcher)
Download **NoExcuse Launcher**, pick any detected game, check **NoExcuse-SR**, and click **Install / Update**. Updates, SHA-256 checks, backups, and OptiScaler plugin installs are handled automatically.

### Option B — Standalone ZIP (3 Steps)
1. **Download & Extract:** Grab the latest release ZIP from **[Releases](https://github.com/versodv/noexcuse-sr/releases/latest)** and extract it to any folder.
2. **Run `install_game.bat`:** Double-click **`install_game.bat`** (or drag your game folder onto it):
   - **First-time PC setup (automatic):** Finds your official AMD FSR `4.1.2.4555` DLL (or helps download the official AMD FidelityFX SDK) and builds the shared shader cache once on RDNA 3 / RDNA 2 (~15–30 s; skipped automatically on RDNA 4).
   - **Game setup:** Picks your game from Steam, Epic, GOG, Xbox, EA, Ubisoft, or any custom folder. Original files are safely backed up and can be restored anytime with `uninstall_game.bat`.
3. **Play:** Launch your game, enable **FSR** in graphics settings, and press **`Home`** to switch modes and adjust **RCAS Sharpness** live.

---

## Live In-Game Modes (`[Home]` — No Restart)

Switch between all three modes live on **RDNA 3 & RDNA 2** (measured on RX 7800 XT vs stock AMD FSR 4.1.2):

| Mode | Best For | 1440p Quality (RX 7800 XT) | 4K Performance (RX 7800 XT) |
| :--- | :--- | :---: | :---: |
| **`FSR4+`** *(Default)* | Best image quality — cleaner than stock FSR 4-i8 and faster | **−14.0% GPU time** (`1.16×`) | **−19.7% GPU time** (`1.25×`) |
| **`FSR4-`** | Balanced performance boost with smooth frametimes and anti-shimmer | **−36.8% GPU time** (`1.58×`) | **−40.5% GPU time** (`1.68×`) |
| **`FSR4- Lite`** | Maximum FPS gain with flat frametimes | **−48.6% GPU time** (`1.95×`) | **−52.6% GPU time** (`2.11×`) |

*Note: `FSR4-` and `FSR4- Lite` trade some fine detail for higher performance.*

---

## Key Features

- **Unified `[Home]` Menu with [NoExcuse-FG](https://github.com/versodv/noexcuse-fg):** Automatically integrates `SR Mode` and `RCAS` right inside NoExcuse-FG's `[Home]` overlay when both are installed, with **12 themes** synced with NoExcuse Launcher.
- **Native OptiScaler v10+ Plugin:** Registers a `PLUGINS → NoExcuse-SR` tab directly inside OptiScaler's `[Insert]` menu with zero UI overlap.
- **Standalone Mode:** Works completely standalone with a clean `[Home]` menu (settings save to `noexcuse_sr.ini`).
- **Live Pre-HUD RCAS Sharpness:** Override game sharpening (`Auto`, `Off`, or `10%–100%`) live without restarting.
- **Modular & Monolithic Games:** Supports both `amd_fidelityfx_upscaler_dx12.dll` and single-DLL `amd_fidelityfx_dx12.dll` games (upgrading FSR 3.1 upscaling to FSR 4.1.2 while preserving FG and other effects).

---

## Supported Games & Hardware

- **Games:** Any **DirectX 12** game with native **FSR 3.1+** (`amd_fidelityfx_upscaler_dx12.dll`, `amd_fidelityfx_dx12.dll`, or `amd_fidelityfx_loader_dx12.dll`). Turn on **FSR** in the game's graphics settings to activate NoExcuse-SR. DLSS-only or legacy FSR 3.0 games work in DX12 via **OptiScaler v10+**.
- **RDNA 4 (`RX 9000`):** **Not recommended.** RX 9000 GPUs already support native hardware FSR 4 via AMD Adrenalin, and community reports indicate issues with NoExcuse-SR on RDNA 4. Use **[NoExcuse-FG](https://github.com/versodv/noexcuse-fg)** only with the stock game upscaler.
- **RDNA 3 (`RX 7000` / `780M` / `890M` APUs):** Full `FSR4+` / `FSR4-` / `FSR4- Lite` + live RCAS (verified on RX 7800 XT).
- **RDNA 2 (`RX 6000` / `680M` APUs):** Full `FSR4+` / `FSR4-` / `FSR4- Lite` + live RCAS with Navi 2 APU compatibility shim (community RX 6000 benchmarks welcome).
- **OS:** Windows 10 & Windows 11 (64-bit).

---

## Technical Docs & Releases

- **Architecture, Benchmarks & Build Guide:** [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- **Latest Release Notes & SHA-256 Checksums:** [GitHub Releases](https://github.com/versodv/noexcuse-sr/releases)

---

## Disclaimer & License

This project is an independent **source-available** project governed by its **[All Rights Reserved License](LICENSE)** (personal local builds permitted; redistribution or commercial use prohibited without written permission from `versodv`) and has **no affiliation with or endorsement from AMD**. You must provide your own copy of the official AMD FSR DLLs.
