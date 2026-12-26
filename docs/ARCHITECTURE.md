# NoExcuse-SR — Architecture, Benchmarks & Developer Guide

This document contains the technical internals, shader pipeline design, verified RX 7800 XT synthetic benchmarks, and source-build instructions for **NoExcuse-SR** (`noexcuse-sr`).

---

## 1. Architecture Overview

Instead of patching AMD's legacy power-of-two `FSR4-i8` quantization, NoExcuse-SR reads the RDNA 4 native FP8 (`E4M3FN`) models (Model B + Model A 3×) directly from the user's own official AMD FSR `4.1.2.4555` `amd_fidelityfx_upscaler_dx12.dll`, recalibrates all 38 layers with per-layer **GPTQ Hessian error compensation**, and parallel-compiles 528 unified shaders locally (~10–20s one-time) into a shared PC cache (`%LOCALAPPDATA%\FSR412_RDNA3_Opt\`).

```mermaid
flowchart TB
    Game["Game Engine (DX12)"]
    Game -- "FFX API (Modular or Monolithic)" --> Proxy["src/proxy_dll.cpp\nLock-Free FFX Proxy & GPU Guard"]
    Proxy -- "RDNA 4 (0x7550-0x759F)" --> Native["Native RDNA 4 FP8 Passthrough\n(Zero shader patching, RCAS + Monolithic upgrade)"]
    Proxy -- "RDNA 3 / RDNA 2" --> Cache["%LOCALAPPDATA%\\FSR412_RDNA3_Opt\\\nfsr412_rdna3_opt.bin (528 shaders)"]
    Cache --> Modes["Live [Home] Modes:\nFSR4+ (Full-res Hybrid) · FSR4- (HW-12P) · FSR4- Lite (QTR-12P)"]
    Proxy -- "Non-Upscaler (Monolithic)" --> Host["amd_fidelityfx_dx12.dll.old\n(FG / SwapChain / Denoiser preserved)"]
    Proxy -- "ABI v1 / OptiScaler SDK v3" --> UI["NoExcuse-FG [Home] Menu / OptiScaler Tab /\nStandalone Post-DWM Overlay"]
```

### Runtime & Shader Backend Highlights
- **0-WMMA, 0-`AmdExt`, 0-`alloca` Unified Backend:** Uses Wave64 `dot2add` / DP4A + 9.1 KB `half3` LDS `postpass`, matching stock shaders strictly by `(FNV-1a64 stockHash, stockSize, isModelA)` with atomic all-or-nothing rollback on any mismatch.
- **3 Live Modes (Shared 12 U-Net PSOs):**
  - **`FSR4+` (Default):** Full-resolution Hybrid FP16+INT8 with **0 CommandList hooks** (lock-free fast path).
  - **`FSR4-`:** Half-Width (`2×1`) full 12-pass U-Net + 5-tap prepass + 9.1 KB `3:1` INT8-LDS postpass + `AlphaGuard D`.
  - **`FSR4- Lite`:** Quarter (`2×2`) isotropic full 12-pass U-Net + 5-tap prepass + 9.1 KB `9:3:3:1` INT8-LDS postpass + `AlphaGuard D`.
- **RDNA 4 Native FP8 Guard:** Queries the `ID3D12Device` adapter LUID via DXGI (`0x1002:0x7550–0x759F`). On RDNA 4, shader patching is bypassed completely so `fsr412_core.dll` runs native hardware FP8 WMMA while Monolithic FSR 3.1 → FSR 4.1.2 upgrade and pre-HUD RCAS remain active.
- **RDNA 2/3 APU & Windows 10 Compatibility Shims:** Includes a Navi 2 compatibility shim for `fsr412_core.dll` on integrated RDNA 2/3 APUs, plus an offline SM 6.6 capture shim in `fsr412_transpiler.cpp` for Windows 10 inbox D3D12 runtimes.
- **Double-Wrap & Exact-Dir Installer Guards:** PE64 validation (`inspectCoreDllCandidate` / `tryLoadValidatedCoreDll`) rejects packed `.rsrc`, wrapper markers, and wrapper exports before `LoadLibraryW`, and `scripts/install_game.ps1` enforces `-ExactDir` and `_disabled*` / library-root boundaries.
- **Interoperability & 12 Themes:**
  - **NoExcuse-FG:** Exposes `NoExcuseSR_Menu*` data-driven C ABI v1 (`SR Mode` + `RCAS`) inside NoExcuse-FG's `[Home]` overlay.
  - **OptiScaler (`v10+`):** Exports `OptiPluginInit` (Plugin SDK v3) for a native `PLUGINS → NoExcuse-SR` tab, automatically suppressing the standalone overlay.
  - **Standalone Overlay:** Post-DWM `UpdateLayeredWindow` `[Home]` menu (0.000 ms GPU, zero DXGI/D3D12 hooks) with 12 Launcher-synced themes.

---

## 2. Verified Live RX 7800 XT Benchmarks (`v2.2.0+`)

> [!NOTE]
> **Hardware Verification Status (RDNA 3 vs RDNA 2):** All latency and image-fidelity numbers below were measured live on **RDNA 3 (RX 7800 XT)**. The RDNA 2 (`RX 6000` / `gfx103x`) backend (`NumThreads=(8,4,1)` `pass11`, zero-`alloca` DP4A + LDS) is implemented and dispatch-layout verified against AMD's `FSR4_Int8_Navi2` reference, but has **not yet been benchmarked on physical RDNA 2 hardware** (community RX 6000 reports are welcome).

### 2.1 Image Fidelity vs Exact 9-Tap Bicubic RDNA 4 FP8 Ground Truth (7 Scenes, `512×288`)

Measured live on RX 7800 XT (`verify_gpu_stage2.exe`, 3 standard + 4 unseen OOD scenes — 500× Flash HDR, high-frequency Moire, Dark Fog, Sunset):

| Mode | Stock AMD 4.1.2 (`FSR4-i8`) | `FSR4+` | `FSR4-` (HW-12P + 5-tap) | `FSR4- Lite` (QTR-12P + 5-tap) |
| :--- | :---: | :---: | :---: | :---: |
| Quality (1.5×, Model B) | 57.09 dB | **57.76 dB** (+0.67 dB) | **53.62 dB** (`MaxE 0.3061`) | **52.90 dB** (`MaxE 0.3035`) |
| Performance (2.0×, Model B) | 56.19 dB | **56.61 dB** (+0.42 dB) | **53.37 dB** (`Std3 50.89`) | **52.25 dB** (`Std3 49.91`) |
| Ultra Performance (3.0×, Model A) | 50.83 dB | **52.43 dB** (+1.60 dB) | **47.34 dB** (`MaxE 0.4385`) | **46.67 dB** (`MaxE 0.4171`) |

### 2.2 Clean Idle-GPU Timing (`bench_dlls.exe`, RX 7800 XT, 40 warm + 80 meas)

| Mode / DLL | 1440p Quality Median (Time) | 1440p Even / Odd (`Δ`) | 4K Performance Median (Time) | 4K Even / Odd (`Δ`) |
| :--- | :---: | :---: | :---: | :---: |
| Stock AMD `4.1.2` | 1.658 ms (Baseline) | 1.659 / 1.657 ms (0.002) | 3.679 ms (Baseline) | 3.680 / 3.673 ms (0.006) |
| **`FSR4+`** | **1.427 ms** (**−14.0%**, 1.16×) | 1.427 / 1.428 ms (0.002) | **2.955 ms** (**−19.7%**, 1.25×) | 2.957 / 2.945 ms (0.012) |
| **`FSR4-` (HW-12P + AG)** | **1.047 ms** (**−36.8%**, 1.58×) | 1.053 / 1.045 ms (0.008) | **2.188 ms** (**−40.5%**, 1.68×) | 2.203 / 2.181 ms (0.022) |
| **`FSR4- Lite` (QTR-12P + AG)** | **0.852 ms** (**−48.6%**, 1.95×) | 0.852 / 0.855 ms (0.003) | **1.742 ms** (**−52.6%**, 2.11×) | 1.738 / 1.760 ms (0.022) |

### 2.3 32-Frame Halton-Jitter Shimmer & Anti-Ghosting (`shimmer_gpu2.exe`, `512×288`, Quality 1.5×)

`AlphaGuard D` reuses the 9 LR taps already loaded in `postpass` (0 extra texture loads) to stabilize high-contrast foliage/edge history on `FSR4-` and `FSR4- Lite` without hurting moving-bar, zero-MV flash, or subtle unflagged-motion zones:

| Mode | Static `dY` | Static `rng≥16` | Static `rng≥24` | Wind `rng≥24` | Tree PSNR | All PSNR |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `FSR4+` (untouched) | 0.89 | 0.70% | 0.02% | 16.95% | 38.61 dB | 38.30 dB |
| `FSR4-` (Raw → **`+AlphaGuard D`**) | 1.12 → **1.04** | 2.64% → **1.29%** | 0.67% → **0.08%** (8.4×↓) | 14.95% → **6.38%** | 38.31 → **39.68 dB** | 35.76 → **36.28 dB** |
| `FSR4- Lite` (Raw → **`+AlphaGuard D`**) | 1.39 → **1.13** | 5.92% → **1.86%** | 1.50% → **0.06%** (25×↓) | 12.88% → **5.50%** | 37.93 → **39.37 dB** | 35.03 → **35.69 dB** |

### 2.4 Legacy Full 9-Mode GPU Time (`v2.1.2` / `v2.1.3` reference, `verify_turbo_gpu.exe`, 30 warm + 60 meas)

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

### 2.5 Combined NoExcuse-SR + NoExcuse-FG GPU Time (RX 7800 XT)

Measured live on the same DX12 command list (`bench_sr_fg_combined.exe`, 20 warm + 50 meas median, 2× MLFG at 100% scale, `HUDLess=YES`, NoExcuse-SR `v2.1.0` + NoExcuse-FG `v1.5.7.2`):

| Resolution & Preset | Configuration | SR GPU Time | MLFG GPU Time | Total (SR + FG) | Combined Delta |
| :--- | :--- | :---: | :---: | :---: | :---: |
| 1440p Quality + 2× MLFG | Stock AMD SR 4.1.2 + NoExcuse-FG | 1.618 ms | 1.315 ms | 2.936 ms | Baseline |
| 1440p Quality + 2× MLFG | `FSR4+` + NoExcuse-FG | 1.374 ms | 1.323 ms | 2.694 ms | **−0.242 ms (−8.2%)** |
| 1440p Quality + 2× MLFG | `FSR4-` + NoExcuse-FG | 0.995 ms | 1.311 ms | 2.309 ms | **−0.627 ms (−21.3%)** |
| 4K Performance + 2× MLFG | Stock AMD SR 4.1.2 + NoExcuse-FG | 3.435 ms | 2.539 ms | 5.987 ms | Baseline |
| 4K Performance + 2× MLFG | `FSR4+` + NoExcuse-FG | 2.843 ms | 2.539 ms | 5.397 ms | **−0.590 ms (−9.9%)** |
| 4K Performance + 2× MLFG | `FSR4-` + NoExcuse-FG | 2.079 ms | 2.540 ms | 4.621 ms | **−1.366 ms (−22.8%)** |

- **Game Flag Coverage (`verify_all_flags_proxy.exe`):** 24/24 real-world flag permutations PASS in both `FSR4+` and `FSR4-` (14/14 patched, 0 missed, 0 rollback).

---

## 3. Building Locally From Source

### Prerequisites
- Windows 10/11 + AMD RDNA 3 (`RX 7000` / `780M` / `890M`) or RDNA 2 (`RX 6000` / `680M`) GPU
- MinGW-w64 `g++` (C++17, e.g. `w64devkit`) in `PATH`
- DirectX Shader Compiler (`dxc.exe`, SM 6.6+)
- Your own local official AMD `amd_fidelityfx_upscaler_dx12.dll` (`4.1.2.4555`) *(optional — only needed to transpile the local shader cache)*

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\build.ps1 `
    -OfficialDll "C:\path\to\amd_fidelityfx_upscaler_dx12.dll" `
    -DxcPath "C:\path\to\dxc.exe"
```

This builds `dist\amd_fidelityfx_upscaler_dx12.dll`, `dist\fsr412_transpiler.exe`, `dist\pack_single_dll.exe`, and (when `-OfficialDll` is provided) `dist\fsr412_rdna3_opt.bin` (528 locally compiled shaders — do not redistribute).

---

## 4. Repository Layout

- `src/noexcuse_fp8_gen.h` — RDNA 4 FP8 Model A/B locator, calibrator, GPTQ Hessian + Q3 MSE quantizer, FP16 `dot2add` + `uint2` LDS `postpass`, `FSR4-` `10×18` direct `half2` 3:1 loader, and `FSR4+` / Half-Width `FSR4-` HLSL generators.
- `src/fsr412_transpiler.cpp` — 3-tier, dual-model 528-shader unified transpiler (`--turbo`) with RDNA 4 auto-skip guard.
- `src/proxy_dll.cpp`, `src/proxy_dll.def` & `src/version.rc` — Lock-free Modular + Monolithic proxy DLL (`FileVersion 4.1.2.4555`) with RDNA 4 Native FP8 passthrough guard, Navi 2 APU shim, PE64 double-wrap validation, atomic rollback protection, dynamic CL vtable-reset-safe `FSR4+`/`FSR4-`/`FSR4- Lite` switching, live pre-HUD RCAS sharpness override, OptiScaler Plugin SDK v3 (`OptiPluginInit`), and `NoExcuseSR_Menu*` ABI v1 exports.
- `src/sr_overlay.h` — Zero-hook post-DWM `UpdateLayeredWindow` standalone `[Home]` overlay.
- `src/cache_format.h` — `F4R3` v2 backwards-compatible binary cache format (`FNV-1a64`, `FLAG_MODEL_A`, `FLAG_TURBO_ODD_VARIANT`, `FLAG_TURBO_HALF_X`, `FLAG_TURBO_HALF_Y`, `FLAG_LITE_VARIANT`).
- `src/pack_single_dll.cpp` — Optional local personal single-DLL packer.
- `shaders/prepass_opt.hlsl` — Wave64 + 4 KB LDS prepass template (`LINEAR`, `NON_LINEAR`, `sRGB`, `PQ`).
- `third_party/ffx_sdk/` — Official MIT-licensed AMD FidelityFX SDK C headers.
- `scripts/` — `build.ps1`, `install_game.ps1`, `install_game.bat`, `uninstall_game.bat`.
