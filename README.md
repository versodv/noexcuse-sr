# NoExcuse-SR (`v2.0.0`)

**Hybrid FP16+INT8 RDNA 4 FP8-Derived Super Resolution for AMD RDNA 2 (`RX 6000` / `gfx103x`) & RDNA 3 (`RX 7000` / `gfx11xx`)**

NoExcuse-SR is a zero-proprietary-blob local transpiler and drop-in FidelityFX DX12 upscaler proxy for AMD RDNA 2 & RDNA 3 GPUs. Instead of patching AMD's legacy power-of-two `FSR4-i8` quantization, NoExcuse-SR reads the **RDNA 4 Native FP8 (`E4M3FN`) models** (`Model B` + `Model A 3×`) directly from the user's own local official `amd_fidelityfx_upscaler_dx12.dll` (`4.1.2.4555`), recalibrates all 38 layers with per-channel symmetric scales + full 256-level ReLU-shifted INT8 + Q3 MSE-optimal weight scaling, and compiles a **unified 0-WMMA, 0-`AmdExt`, 0-`alloca` Hybrid FP16+INT8 pipeline** across all **14/14 passes (192 shader permutations)**:
- **VGPR-Diet Full Internal-FP16 `postpass` (`dot2add` + `9.1 KB` `half3`-Packed Dual-Reuse LDS):** Keeps `W1, W2, W3, W4` unquantized in native FP16 (`v_dot2_f32_f16`, `51.2 TFLOPS` on RX 7800 XT — `1.91×` Wave64 INT8 `dot4`!) with early `rw_recurrent_0` write (`-16 VGPR`), `half4` kernel storage (`-8 VGPR`), streamed two-half `W2→W3` (`-8 VGPR`), and `half3`-packed `9.1 KB` color LDS covering **all modes including Native AA `1.0×`** (`34×34 = 1156` LR pixels, `-33%` LDS reads). Beats both Stock (`-33.4%`) and RDNA 3 FP16/INT8 WMMA on RX 7800 XT (`0.252 ms` vs Stock `0.379 ms`)!
- **Unified Wave64 Direct-Load DP4A (`pass1–12`) + 4 KB LDS `prepass`:** Replaces AMD's `alloca`-heavy passes and `pass6` WMMA (`-40%` faster than Stock, `0 AmdExt`) with zero-spill `cs_6_6` shaders and untouched D3D12 Root Signatures on both **RDNA 2 (`RX 6000` / `680M` / Steam Deck)** and **RDNA 3 (`RX 7000` / `780M` / `890M`)**!

> **Zero Proprietary AMD Blobs:** This repository contains **zero** AMD binaries, weights, or DXIL blobs. Everything is compiled locally from the user's own official `amd_fidelityfx_upscaler_dx12.dll` using `dxc.exe`.

---

## Key Features

- **Higher Fidelity than Stock AMD `FSR4-i8` Across All 3 Upscale Ratios (vs Exact RDNA 4 FP8 Ground Truth):**
  - **Hybrid Internal-FP16 `postpass` (`dot2add`):** Eliminates all internal INT8 quantization error in the final reconstruction & bilateral kernel prediction stage (`W1, W2, W3, W4` in FP16 with power-of-2 exponent boost `G1=64` for zero FP16 subnormal loss), lifting Quality to **`+1.31 dB`** (7/7 wins), Performance to **`+1.89 dB`** (`MoireHF +5.40 dB`), and Ultra Performance `Model A` to **`+0.11 dB`** (first time beating Stock on `3×` Model A!).
  - **Per-Channel Symmetric `ScratchBuffer` INT8 (`zp = 0`)**: Preserves 100% compatibility with AMD's 3×3 zero-padding passes (`passX_post`) while eliminating Stock's coarse power-of-two channel zeroing and HDR clipping.
  - **Full 256-Level ReLU-Shifted Hidden Activations (`[-128, +127]`)**: Doubles effective resolution (`+6 dB`) across all hidden layers at **0 extra runtime ALU** (zero-point offset folded into `W3` biases at compile time; ReLU clamp merged into `pack_clamp_s8`).
  - **Q3 Per-Channel MSE-Optimal Weight Scaling**: Minimizes per-channel L2 weight quantization error offline (`0.000 ms` GPU overhead).
  - **Dual-Model Support (192 Shaders)**: Full `Model B` (Native AA / Quality / Balanced / Performance + DRS) and `Model A` (`>= 2.985×` Ultra Performance) coverage across Bucket A (`<= 1080p`), Bucket B (`1440p–4K`), `SDR`, `HDR`, `sRGB`, `PQ/HDR10`, `NON_LINEAR`, `UE5` (`DEPTH_INV | DISP_RES_MV | DEPTH_INF | DRS | RCAS`).
- **Faster Across All 9 Modes on Both RDNA 2 & RDNA 3 (`~+13%–29%` typical on RX 7800 XT; `±3–4%` run-to-run Stock clock variance):**
  - **Unified 0-WMMA, 0-`AmdExt`, 0-`alloca` Backend:** Live RX 7800 XT profiling proved Wave64 FP16 `dot2add` + `9.1 KB` `half3` LDS `postpass` (`0.252 ms`) and Wave64 DP4A `pass6` (`0.024 ms`) outperform both INT8 WMMA (`0.305 ms` / `0.030 ms`) and FP16 WMMA (`0.386 ms`) while leaving D3D12 Root Signatures completely untouched!
  - **Native AA `1.0×` Breakthrough:** Packing the color LDS tile as `half3` (`2 uint`/px = `9.1 KB`) fits Native AA's full `34×34` tile inside LDS without occupancy loss, delivering **`~+25–29%`** on Native AA (`1080p NAA ~0.97 ms`, `1440p NAA ~1.69 ms`).
  - **RDNA 2 (`RX 6000` / `gfx103x`, auto-detected):** Eliminates all 30+ `alloca` scratch-memory spills in AMD's stock `FSR4_Int8_Navi2` shaders, adds 4 KB LDS to `prepass` and 9.1 KB `half3` LDS to `postpass`, and emits native `NumThreads=(8,4,1)` `pass11` (`0 diffBytes` GPU-verified).
- **Lock-Free Proxy & Atomic Safety (`src/proxy_dll.cpp`):**
  - **Lock-free hot path** on `ID3D12Device` hooks and `ffxDispatch` (`0.03 ms` CPU overhead, zero multi-threaded PSO contention).
  - **Untouched D3D12 Root Signatures:** With `FLAG_NEEDS_AMD_EXT_UAV = 0/192`, `hkCreateRootSig` is bypassed completely on both RDNA 2 and RDNA 3.
  - **Atomic `14/14` or clean `0/14` Stock rollback guard** ensures Stock and NoExcuse `ScratchBuffer` scales can never mix on unknown game flags or versions.
  - **100% Compatible with [NoExcuse-FG](https://github.com/versodv/noexcuse-fg)** in modular FidelityFX games (e.g., Cyberpunk 2077).

---

## Verified Live RX 7800 XT Benchmarks (`v2.0.0`)

### 1. Live GPU Image Fidelity vs Exact RDNA 4 FP8 Ground Truth (7 Scenes, Frame 2)
Measured live on RX 7800 XT (`verify_gpu_all7.exe` / `verify_perf_up_gpu.exe`) against Exact RDNA 4 FP8 bicubic-history ground truth across 3 standard + 4 unseen out-of-distribution (OOD) scenes (`500×` Flash HDR, high-frequency Moire, Dark Fog, Sunset):

| Mode | Stock AMD (`FSR4-i8`) | v1.x (Pure INT8) | **NoExcuse-SR v2.0.0 (Hybrid)** | Gain vs Stock | Highlights |
|---|---:|---:|---:|---:|---|
| **Quality (`1.5×`, Model B)** | `39.75 dB` | `40.81 dB` | **`41.06 dB`** | **`+1.31 dB`** (7/7 wins) | `GameMix +2.41 dB`, `NeonHDR +2.05 dB`, `MaxErr -22.4%` |
| **Performance (`2.0×`, Model B)** | `39.46 dB` | `41.03 dB` | **`41.36 dB`** | **`+1.89 dB`** (7/7 wins) | **`MoireHF +5.40 dB`**, `FlashHD +1.96 dB`, `GameMix +1.90 dB` |
| **Ultra Performance (`3.0×`, Model A)** | `36.88 dB` | `36.85 dB` | **`36.99 dB`** | **`+0.11 dB`** (beats Stock!) | `DarkFog +4.01 dB`, `MoireHF +1.61 dB`, `GameMix +1.20 dB` |

### 2. Live GPU Compute Speed (`bench_proxy.exe`, RX 7800 XT, `30 warm + 50 meas` median)
*(Raw per-pass compute sum at `1440p Quality` via `prof_ne_cli.exe`, `60 warm + 30 meas` median: **`1.7278 ms → 1.4656 ms`**, **`-0.262 ms` / `~+15.2%`**; `postpass`: **`0.3787 → 0.2522 ms`**, `-33.4%`. Stock baseline varies ~3–4% across thermal/boost runs; typical end-to-end speedup is **`~+18–22%`** at 1080p/1440p upscaling and **`~+25–29%`** at Native AA / UW1440 / 4K.)*

| Mode | Resolution | Stock `4.1.2` | **NoExcuse-SR v2.0.0** | Delta | Typical Speedup |
|---|---|---:|---:|---:|---:|
| **720p Quality** | `854×480 → 720p` | `0.660 ms` | **`0.574 ms`** | `-0.086 ms` | **`~+11–13%`** |
| **1080p Native AA** | `1920×1080 → 1080p` | `1.371 ms` | **`0.974 ms`** | `-0.397 ms` | **`~+25–29%`** |
| **1080p Quality** | `1280×720 → 1080p` | `1.116 ms` | **`0.907 ms`** | `-0.209 ms` | **`~+17–19%`** |
| **1440p Native AA** | `2560×1440 → 1440p` | `2.379 ms` | **`1.685 ms`** | `-0.694 ms` | **`~+25–29%`** |
| **1440p Quality** | `1707×960 → 1440p` | `2.034 ms` | **`1.587 ms`** | `-0.447 ms` | **`~+20–22%`** |
| **1440p Balanced** | `1506×847 → 1440p` | `1.983 ms` | **`1.575 ms`** | `-0.408 ms` | **`~+19–21%`** |
| **1440p Performance** | `1280×720 → 1440p` | `1.934 ms` | **`1.562 ms`** | `-0.372 ms` | **`~+18–19%`** |
| **UW 3440×1440 Quality** | `2293×960 → 3440×1440` | `2.829 ms` | **`2.111 ms`** | `-0.718 ms` | **`~+24–26%`** |
| **4K Performance** *(3-run cool med.)* | `1920×1080 → 2160p` | `4.599 ms` | **`3.331 ms`** *(3.321–3.332)* | **`-1.268 ms`** | **`~+26–28%`** |

- **24 Real-World Game Flag Permutations (`verify_all_flags_proxy.exe`):** **24/24 PASS** (`14/14` patched, `0 missed`, `0 rollback`).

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
- `dist\amd_fidelityfx_upscaler_dx12.dll` (proxy DLL)
- `dist\fsr412_rdna3_opt.bin` (192 locally compiled Hybrid FP16+INT8 shaders — **do not redistribute**)

### Game Installation (Two-File Proxy Mode)
1. Rename the game's original `amd_fidelityfx_upscaler_dx12.dll` to `amd_fidelityfx_upscaler_dx12_orig.dll` (or place official `4.1.2.4555` as `amd_fidelityfx_upscaler_dx12_orig.dll`).
2. Copy `dist\amd_fidelityfx_upscaler_dx12.dll` and `dist\fsr412_rdna3_opt.bin` next to it.
3. Verify `%LOCALAPPDATA%\FSR412_RDNA3_Opt\fsr412_rdna3_opt.log` reports `patched 14 optimized shaders (..., 0 missed)`.

*(Optional: Pass `-PackSingleDll` to `scripts\build.ps1` to pack a personal single-file drop-in DLL into `personal_dll\amd_fidelityfx_upscaler_dx12.dll` for your own machine only.)*

---

## Repository Layout
- `src/noexcuse_fp8_gen.h` — RDNA 4 FP8 Model A/B dynamic locator, `256×144` / `384×216` calibrator, Q3 MSE quantizer, VGPR-diet Internal-FP16 `dot2add` + `9.1 KB` `half3` LDS `postpass`, and 14-pass RDNA 2/3 HLSL generator.
- `src/fsr412_transpiler.cpp` — Dual-bucket, dual-model 192-shader local transpiler (unified RDNA 2 & RDNA 3).
- `src/proxy_dll.cpp` & `src/proxy_dll.def` — Lock-free drop-in proxy DLL with atomic rollback protection.
- `src/cache_format.h` — `F4R3` v2 binary cache format (`FNV-1a64` + `FLAG_MODEL_A`).
- `src/pack_single_dll.cpp` — Optional local personal single-DLL packer.
- `shaders/prepass_opt.hlsl` — Wave64 + 4 KB LDS prepass template (`LINEAR`, `NON_LINEAR`, `sRGB`, `PQ`).
- `third_party/ffx_sdk/` — Official MIT-licensed AMD FidelityFX SDK C headers.
- `scripts/build.ps1` — Portable build script.

---

## License
Source-Available — All Rights Reserved. See [LICENSE](LICENSE). Files under `third_party/ffx_sdk/` remain under AMD's original MIT License.
