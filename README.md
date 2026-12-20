# NoExcuse-SR v2.1.3

Hybrid FP16+INT8 (`FSR4+`) and Flat Half-Width 12-Pass U-Net (`FSR4-`) Super Resolution for AMD RDNA 3 (RX 7000 / `gfx11xx`) and RDNA 2 (RX 6000 / `gfx103x`), with live pre-HUD **RCAS Sharpness** override.

[![Latest Release](https://img.shields.io/github/v/release/versodv/noexcuse-sr?label=Release&color=ff429e)](https://github.com/versodv/noexcuse-sr/releases/latest)
[![License: Source-Available](https://img.shields.io/badge/License-Source--Available%20(All%20Rights%20Reserved)-orange.svg)](LICENSE)
[![NoExcuse-FG Compatible](https://img.shields.io/badge/NoExcuse--FG-v1.5.7.7%2B%20ABI%20v1%20Menu-00d4ff)](https://github.com/versodv/noexcuse-fg)

> [!IMPORTANT]
> **License (Source-Available — All Rights Reserved):** Building from source for your own **personal use is allowed**. Redistributing the source code, modified versions, or compiled binaries is **prohibited**. See [LICENSE](LICENSE) for full terms.

NoExcuse-SR is a zero-proprietary-blob local transpiler and drop-in FidelityFX DX12 upscaler proxy (supporting both **Modular** `amd_fidelityfx_upscaler_dx12.dll` and **Monolithic** single-DLL `amd_fidelityfx_dx12.dll` games). Instead of patching AMD's legacy power-of-two `FSR4-i8` quantization, it reads the RDNA 4 native FP8 (`E4M3FN`) models (Model B + Model A 3×) directly from your own official AMD FSR 4.1.2.4555 `amd_fidelityfx_upscaler_dx12.dll`, recalibrates all 38 layers with per-layer **GPTQ Hessian error compensation**, and compiles 384 unified shaders (192 `FSR4+` + 192 `FSR4-`) into a shared PC cache (`%LOCALAPPDATA%\FSR412_RDNA3_Opt\`) on a 0-WMMA, 0-`AmdExt`, 0-`alloca` backend — with live in-game `[Home]` switching (`FSR4+`/`FSR4-` + pre-HUD `RCAS` sharpness) and automatic single-menu integration with [NoExcuse-FG v1.5.7.7+](https://github.com/versodv/noexcuse-fg) (`NoExcuseSR_Menu*` ABI v1; legacy exports remain compatible with `v1.5.7.2+` for `SR Mode` and `v1.5.7.5+` for legacy `RCAS`). While `FSR4+` targets higher fidelity than stock AMD `FSR4-i8`, **`FSR4-` trades image fidelity (scoring below stock AMD `FSR4-i8` in PSNR) for maximum GPU time reduction**.

> [!CAUTION]
> **Single-Player Games Only:** Do not use NoExcuse-SR in online or multiplayer games protected by Anti-Cheat (EAC, BattlEye, Ricochet, Vanguard, VAC, etc.), as DLL proxies and runtime hooks can trigger an account ban.

> [!IMPORTANT]
> **Zero Proprietary AMD Blobs:** This repository and its release archives contain zero AMD binaries, neural weights, or DXIL blobs. All shaders are compiled locally from your own official AMD `amd_fidelityfx_upscaler_dx12.dll` (version `4.1.2.4555`) using `dxc.exe`.

> [!NOTE]
> **Hardware Verification Status (RDNA 3 vs RDNA 2):** All latency and image-fidelity numbers below were measured live on **RDNA 3 (RX 7800 XT)**. The RDNA 2 (`RX 6000` / `gfx103x`) backend (`NumThreads=(8,4,1)` `pass11`, zero-`alloca` DP4A + LDS) is implemented and dispatch-layout verified against AMD's `FSR4_Int8_Navi2` reference, but has **not yet been benchmarked on physical RDNA 2 hardware** (community RX 6000 reports are welcome).

---

## Live In-Game Modes (`[Home]` — No Restart)

| Mode | Goal | Architecture | 1440p Quality (RX 7800 XT) | 4K Performance (RX 7800 XT) | Frametime |
| :--- | :--- | :--- | :---: | :---: | :--- |
| `FSR4+` (Default) | Higher fidelity than Stock FSR 4 + lower GPU time at 1080p–4K | Full-res Hybrid FP16+INT8 (`dot2add` + 9.1 KB `half3` LDS `postpass`, 0 CommandList hooks) | 1.439 ms (**−13.8% time**, 1.16×) | 2.967 ms (**−20.0% time**, 1.25×) | Flat |
| `FSR4-` | Maximum GPU time reduction with zero sawtooth | Half-Width (2×1) full 12-pass RDNA 4 FP8 U-Net every frame (`W2/2 × H2` + 3:1 bilinear upsample, full 1/2–1/4–1/8 disocclusion rejection) | 1.030 ms (**−38.3% time**, 1.62×) | 2.194 ms (**−40.9% time**, 1.69×) | Flat (0.006 ms delta) |

*Note on `720p Quality`: At very low output resolution (1280×720), fixed pass overhead makes `FSR4+` slightly slower than Stock (0.563 vs 0.545 ms, +3.2% time), while `FSR4-` still cuts GPU time by −14.6% (0.465 ms). All 1080p–4K modes are faster in both `FSR4+` and `FSR4-`.*

### Coexistence with NoExcuse-FG & Live Pre-HUD RCAS Sharpness
- **With [NoExcuse-FG v1.5.7.7+](https://github.com/versodv/noexcuse-fg/releases/latest) (ABI v1 Menu):** NoExcuse-SR detects `NoExcuseFG_HasMenu` automatically, hides its standalone overlay, and exposes both `SR Mode: [FSR4+] [FSR4-]` and **`RCAS: [-] [Auto/Off/10–100%] [+] [Auto]`** inside NoExcuse-FG's decoupled `[Home]` menu via `NoExcuseSR_Menu*` ABI v1 (for both Modular and Monolithic games). Backwards compatible with legacy `NoExcuse-FG` exports (`v1.5.7.2+` for `SR Mode`, `v1.5.7.5+` for legacy `RCAS`).
- **Standalone (NoExcuse-SR only):** Press `Home` to open the post-DWM `UpdateLayeredWindow` menu (0.000 ms GPU, 0 DXGI/D3D12 hooks — unaffected by game motion blur, bloom, ACES tonemapping, or HDR10 PQ) to switch `FSR4+ / FSR4-` and pre-HUD `RCAS` sharpness live. Selections persist in `noexcuse_sr.ini` (`Mode=...`, `Sharpness=Auto|Off|10..100`).

---

## Verified Live RX 7800 XT Benchmarks (v2.1.2 / v2.1.3)

### 1. Image Fidelity vs Exact 9-Tap Bicubic RDNA 4 FP8 Ground Truth (7 Scenes, Test Resolution: `512×288`)

> [!NOTE]
> **Measurement Harness Changed in `v2.1.2`:** `v2.1.1` and earlier READMEs used `verify_gpu_all7.exe` / `verify_perf_up_gpu.exe` (Frame 2), whereas `v2.1.2+` uses `verify_gpu_stage2.exe` against exact 9-tap bicubic RDNA 4 FP8 ground truth at `512×288`. Consequently, the dB figures below **cannot be directly compared** to dB numbers reported in `v2.1.1` and earlier READMEs (the `vs v2.1.1` deltas shown in the table compare `v2.1.1` and `v2.1.2` evaluated on the same `v2.1.2` harness).

Measured live on RX 7800 XT (`verify_gpu_stage2.exe`, 3 standard + 4 unseen OOD scenes — 500× Flash HDR, high-frequency Moire, Dark Fog, Sunset):

| Mode | Stock AMD 4.1.2 (`FSR4-i8`) | `FSR4+` (v2.1.2 GPTQ) | Gain vs Stock | `FSR4-` (v2.1.2 HW-12P) |
| :--- | :---: | :---: | :---: | :---: |
| Quality (1.5×, Model B) | 57.09 dB | **57.76 dB** | **+0.67 dB** | **53.62 dB** (`MaxE 0.3125`) |
| Performance (2.0×, Model B) | 56.19 dB | **56.61 dB** | **+0.42 dB** (`+0.68 dB` vs v2.1.1) | **53.35 dB** (`Std3 50.83`) |
| Ultra Performance (3.0×, Model A) | 50.83 dB | **52.43 dB** | **+1.60 dB** (`+0.67 dB` vs v2.1.1) | **47.32 dB** (`+0.69 dB` vs v2.1.1) |

*16-frame static diagonal sword TAA vs 4×4 SSAA GT (`1516×852 → 2560×1440`): `FSR4+` `32.60 dB` Full / `37.83 dB` SwordCrop vs Stock AMD 4.1.2 `31.83 dB` Full / `36.76 dB` SwordCrop (**+0.77 / +1.07 dB**).*
*`v2.1.2` postpass & `FSR4-` `10×18` loader speedups (interleaved A/B vs `v2.1.1` on RX 7800 XT): `1440p Q` `1.4026 → 1.3891 ms` (`FSR4+`) / `0.9887 → 0.9740 ms` (`FSR4-`), `1440p NativeAA` `1.0520 → 1.0211 ms` (`FSR4-`, **−3.0%**), `4K Perf` `2.1486 → 2.1026 ms` (`FSR4-`, **−2.1%**).*

### 2. Standalone Upscaler GPU Time (`verify_turbo_gpu.exe`, RX 7800 XT, 30 warm + 60 meas)
Percentages below report **GPU time reduction** (`(new − stock) / stock`), alongside effective upscaler throughput ratio (`stock / new`). Stock clocks vary ~3–4% across thermal runs.

| Mode | Resolution | Stock 4.1.2 | `FSR4+` | `FSR4+` Time | `FSR4-` (HW-12P) | `FSR4-` Time (Throughput) | `FSR4-` Even / Odd |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| 720p Quality | 854×480 → 720p | 0.545 ms | 0.563 ms | +3.2% | 0.465 ms | **−14.6%** (1.17×) | 0.466 / 0.466 ms |
| 1080p Native AA | 1920×1080 → 1080p | 1.038 ms | 0.857 ms | **−17.4%** | 0.701 ms | **−32.4%** (1.48×) | 0.658 / 0.654 ms |
| 1080p Quality | 1280×720 → 1080p | 0.954 ms | 0.842 ms | **−11.8%** | 0.683 ms | **−28.4%** (1.40×) | 0.638 / 0.643 ms |
| 1440p Native AA | 2560×1440 → 1440p | 1.819 ms | 1.486 ms | **−18.3%** | 1.079 ms | **−40.7%** (1.69×) | 1.069 / 1.066 ms |
| 1440p Quality | 1707×960 → 1440p | 1.670 ms | 1.439 ms | **−13.8%** | 1.030 ms | **−38.3%** (1.62×) | 1.031 / 1.023 ms |
| 1440p Balanced | 1506×847 → 1440p | 1.653 ms | 1.419 ms | **−14.2%** | 1.032 ms | **−37.6%** (1.60×) | 1.028 / 1.024 ms |
| 1440p Performance | 1280×720 → 1440p | 1.635 ms | 1.415 ms | **−13.4%** | 1.024 ms | **−37.4%** (1.60×) | 1.020 / 1.026 ms |
| UW 3440×1440 Quality | 2293×960 → 3440×1440 | 2.394 ms | 1.920 ms | **−19.8%** | 1.417 ms | **−40.8%** (1.69×) | 1.408 / 1.414 ms |
| 4K Performance | 1920×1080 → 2160p | 3.709 ms | 2.967 ms | **−20.0%** | 2.194 ms | **−40.9%** (1.69×) | 2.183 / 2.191 ms |

### 3. Combined NoExcuse-SR v2.1.0 + NoExcuse-FG v1.5.7.2 GPU Time (RX 7800 XT)
Measured live on the same DX12 command list (`bench_sr_fg_combined.exe`, 20 warm + 50 meas median, 2× MLFG at 100% scale, `HUDLess=YES`):

| Resolution & Preset | Configuration | SR GPU Time | MLFG GPU Time | Total (SR + FG) | Combined Delta |
| :--- | :--- | :---: | :---: | :---: | :---: |
| 1440p Quality + 2× MLFG | Stock AMD SR 4.1.2 + NoExcuse-FG | 1.618 ms | 1.315 ms | 2.936 ms | Baseline |
| 1440p Quality + 2× MLFG | `FSR4+` + NoExcuse-FG | 1.374 ms | 1.323 ms | 2.694 ms | **−0.242 ms (−8.2%)** |
| 1440p Quality + 2× MLFG | `FSR4-` + NoExcuse-FG | 0.995 ms | 1.311 ms | 2.309 ms | **−0.627 ms (−21.3%)** |
| 4K Performance + 2× MLFG | Stock AMD SR 4.1.2 + NoExcuse-FG | 3.435 ms | 2.539 ms | 5.987 ms | Baseline |
| 4K Performance + 2× MLFG | `FSR4+` + NoExcuse-FG | 2.843 ms | 2.539 ms | 5.397 ms | **−0.590 ms (−9.9%)** |
| 4K Performance + 2× MLFG | `FSR4-` + NoExcuse-FG | 2.079 ms | 2.540 ms | 4.621 ms | **−1.366 ms (−22.8%)** |

*MLFG compute time remains unchanged across all three SR modes (0.000–0.008 ms variance), confirming zero runtime interference between NoExcuse-SR and NoExcuse-FG.*
*Note: Measured with NoExcuse-SR `v2.1.0` + NoExcuse-FG `v1.5.7.2`; does not include `NoExcuse-SR v2.1.2+` postpass and `FSR4-` loader speedups.*

- **Game Flag Coverage (`verify_all_flags_proxy.exe`):** 24/24 real-world flag permutations PASS in both `FSR4+` and `FSR4-` (14/14 patched, 0 missed, 0 rollback).

---

## Tested Games

No real-game verification logs are stored in this repository yet. Community reports are welcome.

| Game | GPU | Layout (Modular / Monolithic / Loader) | Mode Tested | Notes |
| :--- | :--- | :--- | :--- | :--- |
| `TODO` | `TODO` | `TODO` | `TODO` | `TODO` |

## Real-Game FPS Benchmarks

`TODO` — Sections 2 and 3 above report synthetic DX12 GPU timings (`verify_turbo_gpu.exe`, `bench_sr_fg_combined.exe`). Controlled real-game FPS captures have not yet been published in this repository.

---

## Quick Install (From GitHub Releases)

1. Download `noexcuse-sr-v2.1.3-release.zip` from [Releases](https://github.com/versodv/noexcuse-sr/releases/latest) and extract it.
2. Double-click `install_game.bat` (or drag and drop your game folder onto it):
   - **Automatic PC Setup (one-time):** Automatically locates your official AMD FSR `4.1.2.4555` DLL (or downloads the official AMD FidelityFX SDK v2.4.0 with 1 click), reuses `dxc.exe` if already present, and builds the shared 384-shader cache once into `%LOCALAPPDATA%\FSR412_RDNA3_Opt\` (zero per-game 70 MB duplication).
   - **Universal Game Auto-Discovery:** Detects installed FSR games across Steam, Epic, GOG, Xbox, EA, Ubisoft, Battle.net, and common folders (or accepts any manual folder). Supports **Modular** (`amd_fidelityfx_upscaler_dx12.dll`), **Monolithic single-DLL** (`amd_fidelityfx_dx12.dll` — upgrades FSR 3.1 Upscaler to FSR 4.1.2 while preserving FG/SwapChain/Denoiser), and **FFX Loader** layouts with automatic UAC elevation for `Program Files`.
   - Restore original files cleanly anytime using `uninstall_game.bat`.
3. *(Optional)* Install [NoExcuse-FG v1.5.7.7+](https://github.com/versodv/noexcuse-fg/releases/latest) in the same folder for decoupled ABI v1 unified `[Home]` menu control of Multi-Frame Generation, `FSR4+ / FSR4-`, and pre-HUD `RCAS` sharpness (legacy exports remain compatible with `v1.5.7.2+` for `SR Mode` and `v1.5.7.5+` for legacy `RCAS`).
4. Launch your game and press `Home` to switch `FSR4+` ↔ `FSR4-` and tune pre-HUD `RCAS` sharpness live.

---

## Building Locally From Source

### Prerequisites
- Windows 10/11 + AMD RDNA 3 (`RX 7000` / `780M` / `890M`) or RDNA 2 (`RX 6000` / `680M`) GPU
- MinGW-w64 `g++` (C++17, e.g. `w64devkit`) in `PATH`
- DirectX Shader Compiler (`dxc.exe`, SM 6.6+)
- Your own local official AMD `amd_fidelityfx_upscaler_dx12.dll` (`4.1.2.4555`)

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\build.ps1 `
    -OfficialDll "C:\path\to\amd_fidelityfx_upscaler_dx12.dll" `
    -DxcPath "C:\path\to\dxc.exe"
```

This produces `dist\amd_fidelityfx_upscaler_dx12.dll` and `dist\fsr412_rdna3_opt.bin` (384 locally compiled shaders — do not redistribute).

---

## Repository Layout
- `src/noexcuse_fp8_gen.h` — RDNA 4 FP8 Model A/B locator, calibrator, GPTQ Hessian + Q3 MSE quantizer, FP16 `dot2add` + `uint2` LDS `postpass`, `FSR4-` `10×18` direct `half2` 3:1 loader, and `FSR4+` / Half-Width `FSR4-` HLSL generators.
- `src/fsr412_transpiler.cpp` — Dual-bucket, dual-model 384-shader unified transpiler (`--turbo`).
- `src/proxy_dll.cpp`, `src/proxy_dll.def` & `src/version.rc` — Lock-free Modular + Monolithic proxy DLL (`FileVersion 4.1.2.4555`, `ProductVersion 2.1.3`) with atomic rollback protection, dynamic CL vtable-reset-safe `FSR4+`/`FSR4-` switching, live pre-HUD RCAS sharpness override, shared `%LOCALAPPDATA%` cache, legacy `NoExcuseSR_*` interop C ABI, and versioned data-driven `NoExcuseSR_Menu*` ABI v1 exports.
- `src/sr_overlay.h` — Zero-hook post-DWM `UpdateLayeredWindow` standalone `[Home]` overlay (auto-yields to `NoExcuseFG_HasMenu`).
- `src/cache_format.h` — `F4R3` v2 binary cache format (`FNV-1a64`, `FLAG_MODEL_A`, `FLAG_TURBO_ODD_VARIANT`, `FLAG_TURBO_HALF_X`).
- `src/pack_single_dll.cpp` — Optional local personal single-DLL packer.
- `shaders/prepass_opt.hlsl` — Wave64 + 4 KB LDS prepass template (`LINEAR`, `NON_LINEAR`, `sRGB`, `PQ`).
- `third_party/ffx_sdk/` — Official MIT-licensed AMD FidelityFX SDK C headers.
- `scripts/build.ps1`, `scripts/install_game.ps1`, `scripts/install_game.bat`, `scripts/uninstall_game.bat` — Portable build, universal 1-click installer, and clean uninstaller scripts.

---

## License
Source-Available — All Rights Reserved. See [LICENSE](LICENSE). Files under `third_party/ffx_sdk/` remain under AMD's original MIT License.
