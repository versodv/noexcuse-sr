# NoExcuse-SR __TAG__ — RDNA 4 Native FP8 Passthrough Guard (Fixes Half-Black Screen on RX 9000)

> [!NOTE]
> **Hotfix Release (__TAG__ vs v2.2.1):** Fixes half-black rendering on **RDNA 4 (RX 9060 / 9070 / 9070 XT)** GPUs (such as Silent Hill 2, #1). On RDNA 2 & RDNA 3, reuses the existing `v2.2.0` unified **528-shader** cache immediately with zero recompilation wait (`$ShaderPackVer = "v2.2.0"`).

## What's New in __TAG__ (vs v2.2.1)

### 1. RDNA 4 Native FP8 Passthrough Guard (`src/proxy_dll.cpp`, `src/fsr412_transpiler.cpp`, `scripts/install_game.ps1`)
- **Root Cause Fixed (#1):** On RDNA 4 GPUs (`0x1002:0x7550–0x759F`), `fsr412_core.dll` natively dispatches RDNA 4 FP8 WMMA shaders using a different threadgroup grid than RDNA 2/3 INT8 shaders. Previously, the transpiler captured RDNA 4 stock hashes and mapped them to RDNA 3 INT8 shaders, causing only the left half of the screen to render.
- **Runtime Guard (`src/proxy_dll.cpp`):** Dynamically queries the `ID3D12Device` DXGI adapter LUID (`0x1002:0x7550–0x759F`). On RDNA 4, NoExcuse-SR automatically switches to **Native FP8 passthrough mode** (zero shader patching), while preserving **Monolithic FSR 3.1 → FSR 4.1.2 upgrade** and live pre-HUD **RCAS Sharpness** override in the `[Home]` menu and OptiScaler tab.
- **Transpiler & Installer (`src/fsr412_transpiler.cpp`, `scripts/install_game.ps1`):** Detects RDNA 4 GPUs, skips RDNA 2/3 INT8 shader cache compilation (and cleans any stale `fsr412_rdna3_opt.bin`), and installs `fsr412_core.dll` + proxy cleanly.

### 2. Includes Everything from `v2.2.1`
- OptiScaler Plugin SDK v3 native `PLUGINS → NoExcuse-SR` tab (`OptiPluginInit`).
- Runtime PE64 + installer double-wrap prevention, per-game `fsr412_rdna3_opt.log`, and coalescing atomic INI writer.

---

> [!CAUTION]
> **Single-Player Games Only:** Do not use NoExcuse-SR in online or multiplayer games protected by Anti-Cheat (EAC, BattlEye, Ricochet, Vanguard, VAC, etc.).

> [!IMPORTANT]
> **Zero Proprietary AMD Blobs:** This release archive contains only local build/install tools and the lock-free proxy DLL; shaders are generated locally on first install (RDNA 2 & RDNA 3 only).
