# NoExcuse-SR (`v1.1.0`)

**RDNA 4 FP8-Derived Per-Channel INT8 Super Resolution for AMD RDNA 2 (`RX 6000` / `gfx103x`) & RDNA 3 (`RX 7000` / `gfx11xx`)**

NoExcuse-SR is a zero-proprietary-blob local transpiler and drop-in FidelityFX DX12 upscaler proxy for AMD RDNA 2 & RDNA 3 GPUs. Instead of patching AMD's legacy power-of-two `FSR4-i8` quantization, NoExcuse-SR reads the **RDNA 4 Native FP8 (`E4M3FN`) models** (`Model B` + `Model A 3×`) directly from the user's own local official `amd_fidelityfx_upscaler_dx12.dll` (`4.1.2.4555`), recalibrates all 38 layers with per-channel symmetric scales + full 256-level ReLU-shifted INT8 + Q3 MSE-optimal weight scaling, and auto-selects the optimal backend for your GPU across all **14/14 passes (192 shader permutations)**:
- **RDNA 3 (`RX 7000` / `780M` / `890M`):** Hybrid **Wave32 Hardware INT8 WMMA (`0x51000C28`)** on `pass6` & `postpass` + **Direct-Load 0-`alloca` Wave64 `dot4`** (`pass1–5, 7–12`) + **Wave64 + 4 KB LDS** `prepass`.
- **RDNA 2 (`RX 6000` / `680M` / Steam Deck / Raphael iGPU):** **100% 0-WMMA, 0-`AmdExt`, 0-`alloca`** Wave64 Direct-Load `dot4` (`pass1–12`), **4 KB LDS `prepass`**, **9 KB Dual-Reuse LDS `postpass`** (caching both `18×18` feature tile and LR log-color tile), native `NumThreads=(8,4,1)` `pass11`, and **untouched D3D12 Root Signatures**!

> **Zero Proprietary AMD Blobs:** This repository contains **zero** AMD binaries, weights, or DXIL blobs. Everything is compiled locally from the user's own official `amd_fidelityfx_upscaler_dx12.dll` using `dxc.exe`.

---

## Key Features

- **Higher Fidelity than Stock RDNA 3 `FSR4-i8` (7/7 Scenes Won vs Exact RDNA 4 FP8 Ground Truth):**
  - **Per-Channel Symmetric `ScratchBuffer` INT8 (`zp = 0`)**: Preserves 100% compatibility with AMD's 3×3 zero-padding passes (`passX_post`) while eliminating Stock's coarse power-of-two channel zeroing and HDR clipping.
  - **Full 256-Level ReLU-Shifted Hidden Activations (`[-128, +127]`)**: Doubles effective resolution (`+6 dB`) across all 11 ResBlock hidden layers at **0 extra runtime ALU** (zero-point offset folded into `W3` biases at compile time; ReLU clamp merged into `pack_clamp_s8`).
  - **Q3 Per-Channel MSE-Optimal Weight Scaling**: Minimizes per-channel L2 weight quantization error offline (`0.000 ms` GPU overhead).
  - **Dual-Model Support (192 Shaders)**: Full `Model B` (Native AA / Quality / Balanced / Performance + DRS) and `Model A` (`>= 2.985×` Ultra Performance) coverage across Bucket A (`<= 1080p`), Bucket B (`1440p–4K`), `SDR`, `HDR`, `sRGB`, `PQ/HDR10`, `NON_LINEAR`, `UE5` (`DEPTH_INV | DISP_RES_MV | DEPTH_INF | DRS | RCAS`).
- **Faster on Both RDNA 2 & RDNA 3 (Zero `alloca` Register Spills + LDS Tile Caching):**
  - **RDNA 3 (`RX 7800 XT`, verified):** `+8.6%` to `+25.4%` faster (`1440p Q: 2.07 → 1.74 ms [+16.1%]`, `1440p NAA: 2.41 → 1.81 ms [+25.0%]`, `4K P: 4.48 → 3.35 ms [+25.4%]`).
  - **RDNA 2 (`RX 6000` / `gfx103x`, auto-detected):** Eliminates all 30+ `alloca` scratch-memory spills in AMD's stock `FSR4_Int8_Navi2` shaders (`pass1,3,4,6,7,8,9,11`), adds 4 KB LDS to `prepass` and 9 KB dual-reuse LDS to `postpass` (stock Navi2 uses `0 LDS`), emits native `(8,4,1)` `pass11` (`0 diffBytes` GPU-verified), and requires zero WMMA / zero `AmdExt` / zero Root Signature modification. *(End-to-end 192-shader RDNA 2 path verified live on RX 7800 XT: identical `+1.06 dB` Quality / `+1.60 dB` Performance fidelity, `24/24` flags `0 missed`, `pass6 -41%`, `postpass -35%`; physical RX 6000 ms timings welcome via community feedback!)*
- **Lock-Free Proxy & Atomic Safety (`src/proxy_dll.cpp`):**
  - **Lock-free hot path** on `ID3D12Device` hooks and `ffxDispatch` (`0.03 ms` CPU overhead, zero multi-threaded PSO contention).
  - **Conditional Root Signature hook**: `AmdExt` UAV injection runs ONLY on RDNA 3 WMMA caches; on RDNA 2 caches, D3D12 Root Signatures pass through completely unmodified.
  - **Atomic `14/14` or clean `0/14` Stock rollback guard** ensures Stock and NoExcuse `ScratchBuffer` scales can never mix on unknown game flags or versions.
  - **100% Compatible with [NoExcuse-FG](https://github.com/versodv/noexcuse-fg)** in modular FidelityFX games (e.g., Cyberpunk 2077).

---

## Verified Live RX 7800 XT Benchmarks

### 1. Live GPU Image Fidelity vs Exact RDNA 4 FP8 Ground Truth (7 Scenes, Frame 2)
Measured live on RX 7800 XT (`verify_gpu_all7.exe` / `verify_perf_up_gpu.exe`) against Exact RDNA 4 FP8 bicubic-history ground truth across 3 standard + 4 unseen out-of-distribution (OOD) scenes (`500×` Flash HDR, high-frequency Moire, Dark Fog, Sunset):

| Mode | Stock AMD (`FSR4-i8`) | **NoExcuse-SR v1.0.0** | Gain | Highlights |
|---|---:|---:|---:|---|
| **Quality (`1.5×`, Model B)** | `39.75 dB` | **`40.81 dB`** | **`+1.06 dB`** (7/7 wins) | `GameMix +2.19 dB`, `FlashHD +1.47 dB`, `MaxErr -22.0%` |
| **Performance (`2.0×`, Model B)** | `39.46 dB` | **`41.03 dB`** | **`+1.56 dB`** (7/7 wins) | **`MoireHF +4.81 dB`**, `FlashHD +1.97 dB`, `GameMix +1.61 dB` |
| **Ultra Performance (`3.0×`, Model A)** | `36.88 dB` | **`36.85 dB`** | **Model A Parity** | `DarkFog +3.73 dB`, `NeonHDR +1.20 dB`, `MoireHF +1.04 dB` |

### 2. Live GPU Compute Speed (`bench_proxy.exe`, RX 7800 XT, `30 warm + 50 meas` median)

| Mode | Resolution | Stock `4.1.2` | **NoExcuse-SR** | Delta | Speedup |
|---|---|---:|---:|---:|---:|
| **720p Quality** | `854×480 → 720p` | `0.9225 ms` | **`0.8412 ms`** | `-0.08 ms` | **`+8.81%`** |
| **1080p Quality** | `1280×720 → 1080p` | `1.3478 ms` | **`1.2317 ms`** | `-0.12 ms` | **`+8.62%`** |
| **1080p Native AA** | `1920×1080 → 1080p` | `1.5796 ms` | **`1.2636 ms`** | `-0.32 ms` | **`+20.01%`** |
| **1440p Quality** | `1707×960 → 1440p` | `2.0704 ms` | **`1.7378 ms`** | `-0.33 ms` | **`+16.06%`** |
| **1440p Native AA** | `2560×1440 → 1440p` | `2.4076 ms` | **`1.8057 ms`** | `-0.60 ms` | **`+25.00%`** |
| **UW 3440×1440 Quality** | `2293×960 → 3440×1440` | `2.8026 ms` | **`2.1474 ms`** | `-0.66 ms` | **`+23.38%`** |
| **4K Performance** | `1920×1080 → 2160p` | `4.4848 ms` | **`3.3464 ms`** | **`-1.14 ms`** | **`+25.38%`** |

### 3. Real In-Game Benchmark — Cyberpunk 2077 v2.51 (`RX 7800 XT`, `2560×1440`, `FSR 4 Balanced`, `RT Psycho`, `FG=OFF`)

| Metric (`64.24 s` built-in benchmark) | Original AMD `4.1.1` | **NoExcuse-SR v1.0.0** | Delta |
|---|---:|---:|---:|
| **Average FPS** | `54.50` | **`55.57`** | **`+1.07 FPS` (`-0.35 ms/frame`)** |
| **Min / Max FPS** | `46.92 / 66.83` | **`47.68 / 68.45`** | **`+0.76 / +1.62 FPS`** |
| **Total Frames** | `3,501` | **`3,570`** | **`+69 frames`** |

---

## Building Locally

### Prerequisites
- Windows 10/11 + AMD RDNA 2 (`RX 6000` / `680M` / `gfx103x`) or RDNA 3 (`RX 7000` / `780M` / `890M` / `gfx11xx`) GPU
- MinGW-w64 `g++` (`C++17`, e.g., `w64devkit`) in `PATH`
- DirectX Shader Compiler (`dxc.exe`, SM `6.6`+)
- Your own local official AMD `amd_fidelityfx_upscaler_dx12.dll` (`4.1.2.4555`)

### Build & Generate Local Shader Cache
```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\build.ps1 `
    -OfficialDll "C:\path\to\amd_fidelityfx_upscaler_dx12.dll" `
    -DxcPath "C:\path\to\dxc.exe"
```

This produces:
- `build\amd_fidelityfx_upscaler_dx12.dll` (proxy DLL)
- `build\fsr412_rdna3_opt.bin` (192 locally compiled RDNA 3 shaders — **do not redistribute**)

### Game Installation (Two-File Proxy Mode)
1. Rename the game's original `amd_fidelityfx_upscaler_dx12.dll` to `amd_fidelityfx_upscaler_dx12_orig.dll` (or place official `4.1.2.4555` as `amd_fidelityfx_upscaler_dx12_orig.dll`).
2. Copy `build\amd_fidelityfx_upscaler_dx12.dll` and `build\fsr412_rdna3_opt.bin` next to it.
3. Verify `%LOCALAPPDATA%\FSR412_RDNA3_Opt\fsr412_rdna3_opt.log` reports `patched 14 optimized shaders (arch=RDNA3|RDNA2, ..., 0 missed)`.

*(Optional: Pass `-PackSingleDll` to `scripts\build.ps1` to pack a personal single-file drop-in DLL into `personal_dll\amd_fidelityfx_upscaler_dx12.dll` for your own machine only.)*

---

## Repository Layout
- `src/noexcuse_fp8_gen.h` — RDNA 4 FP8 Model A/B dynamic locator, `256×144` / `384×216` calibrator, Q3 MSE quantizer, and 14-pass RDNA 3 HLSL generator.
- `src/fsr412_transpiler.cpp` — Dual-bucket, dual-model 192-shader local transpiler.
- `src/proxy_dll.cpp` & `src/proxy_dll.def` — Lock-free drop-in proxy DLL with atomic rollback & `AmdExt` RootSig injection.
- `src/cache_format.h` — `F4R3` v2 binary cache format (`FNV-1a64` + `FLAG_MODEL_A`).
- `src/pack_single_dll.cpp` — Optional local personal single-DLL packer.
- `shaders/prepass_opt.hlsl` — Wave64 + 4 KB LDS prepass template (`LINEAR`, `NON_LINEAR`, `sRGB`, `PQ`).
- `third_party/ffx_sdk/` — Official MIT-licensed AMD FidelityFX SDK C headers.
- `scripts/build.ps1` — Portable build script.

---

## License
Source-Available — All Rights Reserved. See [LICENSE](LICENSE). Files under `third_party/ffx_sdk/` remain under AMD's original MIT License.
