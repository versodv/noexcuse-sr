# NoExcuse-SR (`v2.1.0`)

**Hybrid FP16+INT8 (`FSR4+`) & Flat Half-Width 12-Pass U-Net (`FSR4-`) Super Resolution for AMD RDNA 2 (`RX 6000` / `gfx103x`) & RDNA 3 (`RX 7000` / `gfx11xx`)**

[![Latest Release](https://img.shields.io/github/v/release/versodv/noexcuse-sr?label=Release&color=ff429e)](https://github.com/versodv/noexcuse-sr/releases/latest)
[![License: Source-Available](https://img.shields.io/badge/License-Source--Available%20(All%20Rights%20Reserved)-orange.svg)](LICENSE)
[![NoExcuse-FG Compatible](https://img.shields.io/badge/NoExcuse--FG-v1.5.7.2%2B%20Unified%20Menu-00d4ff)](https://github.com/versodv/noexcuse-fg)

NoExcuse-SR is a zero-proprietary-blob local transpiler and drop-in FidelityFX DX12 upscaler proxy for AMD RDNA 2 & RDNA 3 GPUs. Instead of patching AMD's legacy power-of-two `FSR4-i8` quantization, NoExcuse-SR reads the **RDNA 4 Native FP8 (`E4M3FN`) models** (`Model B` + `Model A 3×`) directly from your own local official `amd_fidelityfx_upscaler_dx12.dll` (`4.1.2.4555`), recalibrates all 38 layers, and compiles **384 unified shaders** (`192` **`FSR4+`** + `192` **`FSR4-`**) on a unified **0-WMMA, 0-`AmdExt`, 0-`alloca`** backend — with **live in-game `[Home]` switching** and automatic single-menu integration with **[NoExcuse-FG `v1.5.7.2+`](https://github.com/versodv/noexcuse-fg)**!

> **Zero Proprietary AMD Blobs:** This repository contains **zero** AMD binaries, weights, or DXIL blobs. Everything is compiled locally from your own official `amd_fidelityfx_upscaler_dx12.dll` using `dxc.exe`.

---

## Two Live In-Game Modes (`[Home]` — Zero Restart)

| Mode | Purpose | Architecture | RX 7800 XT (`1440p Q` / `4K P`) | Frametime |
|---|---|---|---|---|
| **`FSR4+`** *(Default)* | **Better than Stock FSR 4 (RDNA 4 FP8) + Faster** | Full-resolution Hybrid FP16+INT8 (`dot2add` + `9.1 KB` `half3` LDS `postpass`, `41.06 dB` Q / `+1.31 dB` vs Stock, `0` CommandList hooks) | **`1.44 ms`** (`+14–22%`) / **`2.97 ms`** (`+20–28%`) | 100% Flat |
| **`FSR4-`** | **Better Performance (`+32–41%` faster, Zero Sawtooth)** | **Half-Width (`2×1`) Full 12-Pass RDNA 4 FP8 U-Net** every single frame (`W2/2 × H2` + `3:1` bilinear upsample, full `1/2-1/4-1/8` disocclusion rejection, zero temporal lag) | **`1.03 ms`** (`+38%`) / **`2.19 ms`** (`+41%`, `-1.52 ms`) | **100% Flat** (`0.006 ms` delta) |

### Seamless `NoExcuse-FG` Coexistence
- **With [`NoExcuse-FG v1.5.7.2+`](https://github.com/versodv/noexcuse-fg/releases/latest):** `NoExcuse-SR` automatically yields its standalone overlay and appears as a single **`SR Mode: [FSR4+] [FSR4-]`** control inside `NoExcuse-FG`'s `[Home]` menu (no overlapping menus!).
- **Standalone (`NoExcuse-SR` only):** Press **`Home`** to toggle the built-in post-DWM `UpdateLayeredWindow` menu (`0.000 ms` GPU, `0` DXGI/D3D12 hooks — unaffected by game motion blur, bloom, ACES tonemapping, or HDR10 PQ). Your selection is saved persistently in `noexcuse_sr.ini`.

---

## Verified Live RX 7800 XT Benchmarks (`v2.1.0`)

### 1. Live GPU Image Fidelity vs Exact RDNA 4 FP8 Ground Truth (7 Scenes)
Measured live on RX 7800 XT (`verify_gpu_all7.exe` / `verify_perf_up_gpu.exe`, Frame 2) across 3 standard + 4 unseen out-of-distribution (OOD) scenes (`500×` Flash HDR, high-frequency Moire, Dark Fog, Sunset):

| Mode | Stock AMD (`FSR4-i8`) | v1.x (Pure INT8) | **NoExcuse-SR `FSR4+` (Hybrid)** | Gain vs Stock | Highlights |
|---|---:|---:|---:|---:|---|
| **Quality (`1.5×`, Model B)** | `39.75 dB` | `40.81 dB` | **`41.06 dB`** | **`+1.31 dB`** (7/7 wins) | `GameMix +2.41 dB`, `NeonHDR +2.05 dB`, `MaxErr -22.4%` |
| **Performance (`2.0×`, Model B)** | `39.46 dB` | `41.03 dB` | **`41.36 dB`** | **`+1.89 dB`** (7/7 wins) | **`MoireHF +5.40 dB`**, `FlashHD +1.96 dB`, `GameMix +1.90 dB` |
| **Ultra Performance (`3.0×`, Model A)** | `36.88 dB` | `36.85 dB` | **`36.99 dB`** | **`+0.11 dB`** (beats Stock!) | `DarkFog +4.01 dB`, `MoireHF +1.61 dB`, `GameMix +1.20 dB` |

*`FSR4-` 6-frame live GPU rollout (`verify_turbo_gpu.exe`, 7 scenes, `f=2..5`): Quality Slow `41.28 dB`, **Quality Fast (`9.5 px/f`) `42.35 dB`**, Performance `39.71 dB`, Ultra Performance `39.56 dB`, `3×` sudden HDR Flash `38.67 dB` (zero temporal lag or sawtooth!).*

### 2. Live GPU Compute Speed (`verify_turbo_gpu.exe`, RX 7800 XT, `30 warm + 60 meas`)
*(Note: Stock baseline fluctuates ~3–4% across boost/thermal runs. In standalone `bench_proxy.exe`, `FSR4+` typical end-to-end speedup is `~+18–29%`; below is the direct side-by-side single-session run comparing Stock, `FSR4+`, and `FSR4-`.)*

| Mode | Resolution | Stock `4.1.2` | **`FSR4+`** | **`FSR4-` (HW-12P)** | `FSR4-` Gain | `FSR4-` Even / Odd |
|---|---|---:|---:|---:|---:|---:|
| **720p Quality** | `854×480 → 720p` | `0.545 ms` | `0.563 ms` | **`0.465 ms`** | **`+14.6%`** | `0.466 / 0.466 ms` |
| **1080p Native AA** | `1920×1080 → 1080p` | `1.038 ms` | `0.857 ms` | **`0.701 ms`** | **`+32.4%`** | `0.658 / 0.654 ms` |
| **1080p Quality** | `1280×720 → 1080p` | `0.954 ms` | `0.842 ms` | **`0.683 ms`** | **`+28.4%`** | `0.638 / 0.643 ms` |
| **1440p Native AA** | `2560×1440 → 1440p` | `1.819 ms` | `1.486 ms` | **`1.079 ms`** | **`+40.7%`** | `1.069 / 1.066 ms` |
| **1440p Quality** | `1707×960 → 1440p` | `1.670 ms` | `1.439 ms` | **`1.030 ms`** | **`+38.3%`** | **`1.031 / 1.023 ms`** |
| **1440p Balanced** | `1506×847 → 1440p` | `1.653 ms` | `1.419 ms` | **`1.032 ms`** | **`+37.6%`** | `1.028 / 1.024 ms` |
| **1440p Performance** | `1280×720 → 1440p` | `1.635 ms` | `1.415 ms` | **`1.024 ms`** | **`+37.4%`** | `1.020 / 1.026 ms` |
| **UW 3440×1440 Quality** | `2293×960 → 3440×1440` | `2.394 ms` | `1.920 ms` | **`1.417 ms`** | **`+40.8%`** | **`1.408 / 1.414 ms`** |
| **4K Performance** | `1920×1080 → 2160p` | `3.709 ms` | `2.967 ms` | **`2.194 ms`** | **`+40.9%`** | **`2.183 / 2.191 ms`** |

- **24 Real-World Game Flag Permutations (`verify_all_flags_proxy.exe`):** **`24/24 PASS`** in BOTH `FSR4+` and `FSR4-` (`14/14` patched, `0 missed`, `0 rollback`).

---

## Quick Install (From GitHub Releases)

1. Download **`noexcuse-sr-v2.1.0-release.zip`** from [Releases](https://github.com/versodv/noexcuse-sr/releases/latest) and extract it.
2. Run **`install_game.bat`** and enter your game's binary folder (e.g. `D:\Cyberpunk2077\bin\x64`).
   - If your game ships an older FSR 4.1.1 DLL, pass your local official `4.1.2.4555` DLL via:
     `powershell -ExecutionPolicy Bypass -File .\install_game.ps1 -GameDir "<game_dir>" -OfficialDll "<path\to\4.1.2.4555\amd_fidelityfx_upscaler_dx12.dll>"`
3. *(Optional)* Install **[NoExcuse-FG `v1.5.7.2+`](https://github.com/versodv/noexcuse-fg/releases/latest)** in the same folder to control both Multi-Frame Generation and `FSR4+ / FSR4-` from a single `[Home]` menu.
4. Launch your game and press **`Home`** to switch `FSR4+ ↔ FSR4-` live!

---

## Building Locally From Source

### Prerequisites
- Windows 10/11 + AMD RDNA 2 (`RX 6000` / `680M` / `gfx103x`) or RDNA 3 (`RX 7000` / `780M` / `890M` / `gfx11xx`) GPU
- MinGW-w64 `g++` (`C++17`, e.g., `w64devkit`) in `PATH`
- DirectX Shader Compiler (`dxc.exe`, SM `6.6`+)
- Your own local official AMD `amd_fidelityfx_upscaler_dx12.dll` (`4.1.2.4555`)

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\build.ps1 `
    -OfficialDll "C:\path\to\amd_fidelityfx_upscaler_dx12.dll" `
    -DxcPath "C:\path\to\dxc.exe"
```

This produces `dist\amd_fidelityfx_upscaler_dx12.dll` and `dist\fsr412_rdna3_opt.bin` (384 locally compiled shaders — **do not redistribute**).

---

## Repository Layout
- `src/noexcuse_fp8_gen.h` — RDNA 4 FP8 Model A/B dynamic locator, `256×144` / `384×216` calibrator, Q3 MSE quantizer, VGPR-diet Internal-FP16 `dot2add` + `9.1 KB` `half3` LDS `postpass`, and 14-pass `FSR4+` & Half-Width 12-Pass `FSR4-` HLSL generators.
- `src/fsr412_transpiler.cpp` — Dual-bucket, dual-model 384-shader unified transpiler (`--turbo`).
- `src/proxy_dll.cpp` & `src/proxy_dll.def` — Lock-free drop-in proxy DLL with atomic rollback protection, `FSR4+`/`FSR4-` live switcher, and `NoExcuse-FG` interop C ABI (`NoExcuseSR_*`).
- `src/sr_overlay.h` — Zero-hook post-DWM `UpdateLayeredWindow` standalone `[Home]` overlay (auto-yields to `NoExcuseFG_HasMenu`).
- `src/cache_format.h` — `F4R3` v2 binary cache format (`FNV-1a64`, `FLAG_MODEL_A`, `FLAG_TURBO_ODD_VARIANT`, `FLAG_TURBO_HALF_X`).
- `src/pack_single_dll.cpp` — Optional local personal single-DLL packer.
- `shaders/prepass_opt.hlsl` — Wave64 + 4 KB LDS prepass template (`LINEAR`, `NON_LINEAR`, `sRGB`, `PQ`).
- `third_party/ffx_sdk/` — Official MIT-licensed AMD FidelityFX SDK C headers.
- `scripts/build.ps1` & `scripts/install_game.ps1` — Portable build and local game installer scripts.

---

## License
Source-Available — All Rights Reserved. See [LICENSE](LICENSE). Files under `third_party/ffx_sdk/` remain under AMD's original MIT License.
