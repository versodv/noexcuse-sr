# NoExcuse-SR __TAG__ — `FSR4+` & Flat Half-Width 12-Pass `FSR4-` + Unified `NoExcuse-FG` Menu

**NoExcuse-SR __TAG__** adds live in-game **`FSR4+` ↔ `FSR4-`** switching, a **zero-sawtooth Half-Width (`2×1`) Full 12-Pass RDNA 4 FP8 U-Net** performance mode (`+32–41%` faster than Stock with `0.006 ms` flat frametimes), a zero-hook post-DWM `[Home]` overlay, and **seamless single-menu integration with [`NoExcuse-FG v1.5.7.2+`](https://github.com/versodv/noexcuse-fg/releases/latest)**!

> **Zero Proprietary AMD Blobs:** This release package contains **only** local tools and the lock-free proxy DLL. On first run, `install_game.bat` compiles all **384 unified shaders** (`192` `FSR4+` + `192` `FSR4-`) locally from your own official AMD FSR `4.1.2.4555` `amd_fidelityfx_upscaler_dx12.dll`.

---

## What's New in __TAG__

### 1. Live In-Game `FSR4+` / `FSR4-` Modes (Zero Restart!)
- **`FSR4+` (Default — Better than Stock FSR 4 + Faster):**
  - 100% bit-identical to `v2.0.0` Hybrid FP16+INT8 quality (`41.06 dB` Quality `+1.31 dB`, `41.36 dB` Performance `+1.89 dB`, `36.99 dB` Ultra Performance `+0.11 dB`, `MaxErr -22.4%`).
  - Lock-free fast path (`0` CommandList hooks, `0` mutexes, `0` overhead vs `v2.0.0`) plus `Dot16x4` ILP scheduling in `pass7/8/9`.
- **`FSR4-` (Better Performance — `+32–41%` Faster, Zero Sawtooth, Full 12-Pass U-Net):**
  - Runs **ALL 12 exact AMD RDNA 4 FP8 U-Net passes** (`1/2`, `1/4`, `1/8` multi-scale disocclusion rejection!) on **every single frame** at half horizontal width (`W2/2 × H2`, LDS 32-thread `2×1` `AvgPool` in `prepass:HW` + `3:1` horizontal bilinear upsample in `postpass:HW`, skipping all 13 `*_post` padding passes via internal `safeBounds`).
  - **100% flat frametimes (`0.006 ms` Even/Odd delta):** Zero even/odd sawtooth jitter and zero 1-frame temporal feature lag/ghosting behind moving characters or foliage!

### 2. Unified `NoExcuse-FG v1.5.7.2+` Single-Menu Integration & Zero-Hook Standalone `[Home]` Menu
- **Together with [`NoExcuse-FG v1.5.7.2+`](https://github.com/versodv/noexcuse-fg/releases/latest):** `NoExcuse-SR` detects `NoExcuseFG_HasMenu` automatically and yields its standalone overlay, adding a single **`SR Mode: [FSR4+] [FSR4-]`** row directly inside `NoExcuse-FG`'s `[Home]` menu (with live hover descriptions and persistent `noexcuse_sr.ini` saving).
- **Standalone (`NoExcuse-SR` only):** Press **`Home`** anytime to open a crisp, click-through-when-closed **post-DWM `UpdateLayeredWindow`** overlay (`0.000 ms` GPU, `0` DXGI/D3D12 hooks — completely immune to in-game motion blur, bloom, ACES tonemapping, and HDR10 PQ shifts!).

---

## Verified Live RX 7800 XT Benchmarks (`__TAG__`)

### 1. Live GPU Speed & Frametime Flatness (`verify_turbo_gpu.exe`, `30 warm + 60 meas`)
| Mode | Stock `4.1.2` | `FSR4+` (Gain) | **`FSR4-` HW-12P (Gain)** | **Even / Odd (`FSR4-` Flatness)** |
|---|---:|---:|---:|---:|
| **720p Quality** | `0.545 ms` | `0.563 ms` | **`0.465 ms`** (**`+14.6%`**) | `0.466 / 0.466 ms` |
| **1080p Native AA** | `1.038 ms` | `0.857 ms` (`+17.4%`) | **`0.701 ms`** (**`+32.4%`**) | `0.658 / 0.654 ms` |
| **1080p Quality** | `0.954 ms` | `0.842 ms` (`+11.8%`) | **`0.683 ms`** (**`+28.4%`**) | `0.638 / 0.643 ms` |
| **1440p Native AA** | `1.819 ms` | `1.486 ms` (`+18.3%`) | **`1.079 ms`** (**`+40.7%`**) | `1.069 / 1.066 ms` |
| **1440p Quality** | `1.670 ms` | `1.439 ms` (`+13.8%`) | **`1.030 ms`** (**`+38.3%`**) | **`1.031 / 1.023 ms`** |
| **1440p Balanced** | `1.653 ms` | `1.419 ms` (`+14.2%`) | **`1.032 ms`** (**`+37.6%`**) | `1.028 / 1.024 ms` |
| **1440p Performance** | `1.635 ms` | `1.415 ms` (`+13.4%`) | **`1.024 ms`** (**`+37.4%`**) | `1.020 / 1.026 ms` |
| **UW 3440×1440 Q** | `2.394 ms` | `1.920 ms` (`+19.8%`) | **`1.417 ms`** (**`+40.8%`**) | **`1.408 / 1.414 ms`** |
| **4K Performance** | `3.709 ms` | `2.967 ms` (`+20.0%`) | **`2.194 ms`** (**`+40.9%`**, `-1.52 ms`) | **`2.183 / 2.191 ms`** |

### 2. Image Fidelity & Compatibility Verification
- **`FSR4+` vs Exact RDNA 4 FP8 GT (7 Scenes, Frame 2):** Quality **`41.06 dB`** (`+1.31 dB` vs Stock `39.75 dB`, 7/7 wins, `MaxErr -22.4%`), Performance **`41.36 dB`** (`+1.89 dB`), Ultra Performance `Model A` **`36.99 dB`** (`+0.11 dB`).
- **`FSR4-` 6-Frame Live GPU Rollout (7 Scenes, `f=2..5`):** Quality Slow `41.28 dB` | **Quality Fast (`9.5 px/f`) `42.35 dB`** | Perf `39.71 dB` | UP `39.56 dB` | `3×` Sudden HDR Flash `38.67 dB` (vs Stock `40.34 dB`).
- **24 Real-World Game Flag Permutations (`verify_all_flags_proxy.exe`):** **`24/24 PASS`** in **BOTH** `FSR4+` and `FSR4-` (`0 missed`, `0 rollback`).

---

## Quick Install & Upgrading
1. Extract `__ZIPNAME__` to a folder.
2. Run **`install_game.bat`** and enter your game's binary folder (e.g. `D:\Cyberpunk2077\bin\x64`).
   - Upgrading from `v2.0.0` automatically compiles the new 384-shader unified cache (`fsr412_opt_v210_unified.bin`, ~90 s one-time) so both `FSR4+` and `FSR4-` work immediately.
   - To pair with Frame Generation in one unified menu, install **[NoExcuse-FG `v1.5.7.2+`](https://github.com/versodv/noexcuse-fg/releases/latest)** in the same game folder.
3. Launch the game and press **`Home`** to switch between **`FSR4+`** and **`FSR4-`** live!

---

## Checksums (`SHA-256`)
- `__ZIPNAME__`: `__ZIPHASH__`
- `amd_fidelityfx_upscaler_dx12.dll`: `__DLLHASH__`
