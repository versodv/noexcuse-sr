# NoExcuse-SR __TAG__ — `FSR4+` & Flat Half-Width 12-Pass `FSR4-` + Unified NoExcuse-FG Menu

NoExcuse-SR __TAG__ introduces live in-game `FSR4+` ↔ `FSR4-` switching, a zero-sawtooth Half-Width (2×1) full 12-pass RDNA 4 FP8 U-Net performance mode (cutting upscaler GPU time by **−32% to −41%** at 1080p–4K, or 1.48×–1.69× upscaler throughput), a zero-hook post-DWM `[Home]` overlay, and seamless single-menu integration with [NoExcuse-FG v1.5.7.2+](https://github.com/versodv/noexcuse-fg/releases/latest).

> [!CAUTION]
> **Single-Player Games Only:** Do not use NoExcuse-SR in online or multiplayer games protected by Anti-Cheat (EAC, BattlEye, Ricochet, Vanguard, VAC, etc.).

> [!IMPORTANT]
> **Zero Proprietary AMD Blobs:** This release archive contains only local build/install tools and the lock-free proxy DLL. On first run, `install_game.bat` compiles all 384 unified shaders (192 `FSR4+` + 192 `FSR4-`) locally from your own official AMD FSR Super Resolution DLL (`amd_fidelityfx_upscaler_dx12.dll`, version `4.1.2.4555`).

> [!NOTE]
> **Hardware Verification Status:** All latency and PSNR figures below were measured on **RDNA 3 (RX 7800 XT)**. The RDNA 2 (`RX 6000`) backend is implemented and dispatch-layout verified, but has not yet been benchmarked on physical RDNA 2 hardware.

---

## What's New in __TAG__

### 1. Live In-Game `FSR4+` / `FSR4-` Modes (No Restart)
- **`FSR4+` (Default — Higher Fidelity than Stock + Lower GPU Time at 1080p–4K):**
  - Bit-identical to v2.0.0 Hybrid FP16+INT8 quality (41.06 dB Quality / +1.31 dB, 41.36 dB Performance / +1.89 dB, 36.99 dB Ultra Performance / +0.11 dB, MaxErr −22.4%).
  - Lock-free fast path (0 CommandList hooks, 0 mutexes) plus `Dot16x4` ILP scheduling in `pass7/8/9`. *(At 720p Quality, fixed pass overhead adds +0.018 ms vs Stock; 1080p–4K modes reduce GPU time by −11.8% to −20.0%.)*
- **`FSR4-` (Performance Mode — −32% to −41% GPU Time at 1080p–4K, Zero Sawtooth):**
  - Runs all 12 AMD RDNA 4 FP8 U-Net passes (1/2, 1/4, 1/8 multi-scale disocclusion rejection) on every frame at half horizontal width (`W2/2 × H2`, LDS 32-thread 2×1 `AvgPool` in `prepass:HW` + 3:1 horizontal bilinear upsample in `postpass:HW`, skipping all 13 `*_post` padding passes via internal `safeBounds`).
  - Completely flat frametimes (0.006 ms Even/Odd delta) with zero 1-frame temporal feature lag.

### 2. Unified NoExcuse-FG v1.5.7.2+ Single Menu & Zero-Hook Standalone `[Home]` Menu
- **With [NoExcuse-FG v1.5.7.2+](https://github.com/versodv/noexcuse-fg/releases/latest):** Detects `NoExcuseFG_HasMenu`, suppresses the standalone SR menu, and adds a single `SR Mode: [FSR4+] [FSR4-]` row inside NoExcuse-FG's `[Home]` overlay (persisted in `noexcuse_sr.ini`).
- **Standalone (NoExcuse-SR only):** Press `Home` for a post-DWM `UpdateLayeredWindow` menu (0.000 ms GPU, 0 DXGI/D3D12 hooks — immune to motion blur, bloom, ACES tonemapping, and HDR10 PQ shifts).

---

## Verified Live RX 7800 XT Benchmarks (__TAG__)

### 1. Standalone Upscaler GPU Time (`verify_turbo_gpu.exe`, 30 warm + 60 meas)
| Mode | Stock 4.1.2 | `FSR4+` | `FSR4+` Time | `FSR4-` (HW-12P) | `FSR4-` Time (Throughput) | `FSR4-` Even / Odd |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| 720p Quality | 0.545 ms | 0.563 ms | +3.2% | 0.465 ms | **−14.6%** (1.17×) | 0.466 / 0.466 ms |
| 1080p Native AA | 1.038 ms | 0.857 ms | **−17.4%** | 0.701 ms | **−32.4%** (1.48×) | 0.658 / 0.654 ms |
| 1080p Quality | 0.954 ms | 0.842 ms | **−11.8%** | 0.683 ms | **−28.4%** (1.40×) | 0.638 / 0.643 ms |
| 1440p Native AA | 1.819 ms | 1.486 ms | **−18.3%** | 1.079 ms | **−40.7%** (1.69×) | 1.069 / 1.066 ms |
| 1440p Quality | 1.670 ms | 1.439 ms | **−13.8%** | 1.030 ms | **−38.3%** (1.62×) | 1.031 / 1.023 ms |
| 1440p Balanced | 1.653 ms | 1.419 ms | **−14.2%** | 1.032 ms | **−37.6%** (1.60×) | 1.028 / 1.024 ms |
| 1440p Performance | 1.635 ms | 1.415 ms | **−13.4%** | 1.024 ms | **−37.4%** (1.60×) | 1.020 / 1.026 ms |
| UW 3440×1440 Q | 2.394 ms | 1.920 ms | **−19.8%** | 1.417 ms | **−40.8%** (1.69×) | 1.408 / 1.414 ms |
| 4K Performance | 3.709 ms | 2.967 ms | **−20.0%** | 2.194 ms | **−40.9%** (1.69×) | 2.183 / 2.191 ms |

### 2. Combined NoExcuse-SR + NoExcuse-FG v1.5.7.2 GPU Time (2× MLFG 100%, `HUDLess=YES`)
| Resolution & Preset | Configuration | SR Time | MLFG Time | Total (SR + FG) | Combined Delta |
| :--- | :--- | :---: | :---: | :---: | :---: |
| 1440p Quality + 2× MLFG | Stock SR 4.1.2 + NoExcuse-FG | 1.618 ms | 1.315 ms | 2.936 ms | Baseline |
| 1440p Quality + 2× MLFG | `FSR4+` + NoExcuse-FG | 1.374 ms | 1.323 ms | 2.694 ms | **−0.242 ms (−8.2%)** |
| 1440p Quality + 2× MLFG | `FSR4-` + NoExcuse-FG | 0.995 ms | 1.311 ms | 2.309 ms | **−0.627 ms (−21.3%)** |
| 4K Perf + 2× MLFG | Stock SR 4.1.2 + NoExcuse-FG | 3.435 ms | 2.539 ms | 5.987 ms | Baseline |
| 4K Perf + 2× MLFG | `FSR4+` + NoExcuse-FG | 2.843 ms | 2.539 ms | 5.397 ms | **−0.590 ms (−9.9%)** |
| 4K Perf + 2× MLFG | `FSR4-` + NoExcuse-FG | 2.079 ms | 2.540 ms | 4.621 ms | **−1.366 ms (−22.8%)** |

### 3. Fidelity & Verification
- `FSR4+` vs Exact RDNA 4 FP8 GT (7 scenes, Frame 2): Quality 41.06 dB (**+1.31 dB**), Performance 41.36 dB (**+1.89 dB**), Ultra Performance 36.99 dB (**+0.11 dB**).
- `FSR4-` 6-frame live GPU rollout (7 scenes, f=2..5): Quality Slow 41.28 dB, Quality Fast (9.5 px/f) 42.35 dB, Perf 39.71 dB, UP 39.56 dB, 3× HDR Flash 38.67 dB.
- Game flags (`verify_all_flags_proxy.exe`): **24/24 PASS** in both `FSR4+` and `FSR4-`.

---

## Quick Install & Upgrading
1. Extract `__ZIPNAME__` to a folder.
2. Run `install_game.bat` and enter your game's binary folder (e.g. `D:\Cyberpunk2077\bin\x64`).
   - Upgrading from v2.0.0 builds the 384-shader unified cache (`fsr412_opt_v210_unified.bin`, ~90 s one-time) enabling both `FSR4+` and `FSR4-`.
   - To pair with Frame Generation in one unified menu, install [NoExcuse-FG v1.5.7.2+](https://github.com/versodv/noexcuse-fg/releases/latest) in the same folder.
3. Launch the game and press `Home` to switch between `FSR4+` and `FSR4-` live.

---

## Checksums (`SHA-256`)
- `__ZIPNAME__`: `__ZIPHASH__`
- `amd_fidelityfx_upscaler_dx12.dll`: `__DLLHASH__`
