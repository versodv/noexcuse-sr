# NoExcuse-SR __TAG__ — 3-Tier Architecture (`FSR4+` / `FSR4-` / `FSR4- Lite`) & `AlphaGuard D` Anti-Shimmer

NoExcuse-SR __TAG__ introduces a **3-tier Super Resolution architecture** (`FSR4+`, `FSR4-`, and the new **`FSR4- Lite`**) backed by a unified **528-shader** cache (`~10s` one-time local build), **`AlphaGuard D` anti-shimmer stabilization** for foliage and distant high-contrast edges, and a rewritten **9.1 KB INT8-LDS `postpass`** for `FSR4-` and `FSR4- Lite` — all switchable live in-game via `[Home]` with zero restart.

> [!CAUTION]
> **Single-Player Games Only:** Do not use NoExcuse-SR in online or multiplayer games protected by Anti-Cheat (EAC, BattlEye, Ricochet, Vanguard, VAC, etc.).

> [!IMPORTANT]
> **Zero Proprietary AMD Blobs:** This release archive contains only local build/install tools and the lock-free proxy DLL. On first run, `install_game.bat` locates your official AMD FSR `4.1.2.4555` DLL (or downloads the official AMD FidelityFX SDK v2.4.0 with 1 click) and compiles all 528 unified shaders locally once into `%LOCALAPPDATA%\FSR412_RDNA3_Opt\`.

> [!NOTE]
> **Upgrading from v2.1.x:** `v2.2.0` upgrades the local shader cache format (`v4`, 528 shaders). `install_game.bat` automatically rebuilds `%LOCALAPPDATA%\FSR412_RDNA3_Opt\` once (~10s). For decoupled unified `[Home]` menu hosting (`FSR4+ / FSR4- / Lite` + `RCAS`), pair with [NoExcuse-FG v1.5.7.7+](https://github.com/versodv/noexcuse-fg/releases/latest) (`NoExcuseSR_Menu*` ABI v1).

---

## What's New in __TAG__ (vs v2.1.3)

### 1. New 3-Tier Architecture (`FSR4+` / `FSR4-` / `FSR4- Lite`)
- **`FSR4+` (Default — Untouched):** Full-res Hybrid FP16+INT8 (`1.427 ms` at 1440p Quality **−14.0%**, `2.955 ms` at 4K Performance **−19.7%**; `+0.42` to `+1.60 dB` higher fidelity than Stock AMD `4.1.2`).
- **`FSR4-` (Balanced Speedup):** Half-Width (2×1) full 12-pass U-Net + 5-tap prepass + rewritten `9.1 KB` packed-INT8 LDS `3:1` postpass + `AlphaGuard D` (`1.047 ms` at 1440p Quality **−36.8%**, `2.188 ms` at 4K Performance **−40.5%**, flat frametime `Δ=0.008–0.022 ms`).
- **`FSR4- Lite` (Maximum Flat-Frametime FPS):** Quarter (2×2) isotropic full 12-pass U-Net + 5-tap prepass + `9.1 KB` packed-INT8 LDS `9:3:3:1` postpass + `AlphaGuard D` (`0.852 ms` at 1440p Quality **−48.6% / 1.95×**, `1.742 ms` at 4K Performance **−52.6% / 2.11×**, flat frametime `Δ=0.003–0.022 ms`).

### 2. `AlphaGuard D` Anti-Shimmer Stabilization (Zero Extra Texture Loads)
- Reuses the 9 LR color taps already loaded in `postpass` to stabilize high-contrast foliage and distant-ridge history on `FSR4-` and `FSR4- Lite` (`FSR4+` remains 100% untouched).
- **32-Frame Halton-Jitter Shimmer Benchmark (`shimmer_gpu2.exe`, `512×288`, Quality 1.5×):**
  - `FSR4-`: Static `rng≥24` shimmer cut **8.4×** (`0.67% → 0.08%`), Wind `rng≥24` `14.95% → 6.38%`, Tree PSNR `38.31 → 39.68 dB`.
  - `FSR4- Lite`: Static `rng≥24` shimmer cut **25×** (`1.50% → 0.06%`), Wind `rng≥24` `12.88% → 5.50%`, Tree PSNR `37.93 → 39.37 dB`.
  - Zero ghosting regression on fast disoccluder bar, zero-MV flash, or subtle unflagged motion zones.

### 3. Live 3-Mode `[Home]` Switching (Standalone & NoExcuse-FG Unified Menu)
- Exposes `[FSR4+] [FSR4-] [Lite]` directly in both the standalone post-DWM `[Home]` overlay and NoExcuse-FG's decoupled ABI v1 `[Home]` menu (`noexcuse_sr.ini`: `Mode=FSR4+ | FSR4- | FSR4-Lite`).

---

## Verified Live RX 7800 XT Benchmarks (`bench_dlls.exe`, 40 warm + 80 meas)

| Mode / DLL | 1440p Quality Median (Time) | 1440p Even / Odd (`Δ`) | 4K Performance Median (Time) | 4K Even / Odd (`Δ`) |
| :--- | :---: | :---: | :---: | :---: |
| Stock AMD `4.1.2` | 1.658 ms (Baseline) | 1.659 / 1.657 ms (0.002) | 3.679 ms (Baseline) | 3.680 / 3.673 ms (0.006) |
| **`FSR4+` (__TAG__)** | **1.427 ms** (**−14.0%**, 1.16×) | 1.427 / 1.428 ms (0.002) | **2.955 ms** (**−19.7%**, 1.25×) | 2.957 / 2.945 ms (0.012) |
| **`FSR4-` (__TAG__)** | **1.047 ms** (**−36.8%**, 1.58×) | 1.053 / 1.045 ms (0.008) | **2.188 ms** (**−40.5%**, 1.68×) | 2.203 / 2.181 ms (0.022) |
| **`FSR4- Lite` (__TAG__)** | **0.852 ms** (**−48.6%**, 1.95×) | 0.852 / 0.855 ms (0.003) | **1.742 ms** (**−52.6%**, 2.11×) | 1.738 / 1.760 ms (0.022) |

---

## Quick Install & Upgrading
1. Extract `__ZIPNAME__` to any folder.
2. Double-click `install_game.bat` (or drag your game folder onto it) and select your game from the detected list.
   - To pair with Frame Generation + decoupled unified `[Home]` menu hosting, install [NoExcuse-FG v1.5.7.7+](https://github.com/versodv/noexcuse-fg/releases/latest) in the same folder.
   - Use `uninstall_game.bat` anytime to restore original game files.
3. Launch the game and press `Home` to switch `FSR4+ / FSR4- / FSR4- Lite` and adjust pre-HUD `RCAS` sharpness live.

---

## Checksums (`SHA-256`) & VirusTotal
- `__ZIPNAME__`: `__ZIPHASH__`
- `amd_fidelityfx_upscaler_dx12.dll`: `__DLLHASH__`
- VirusTotal (`__ZIPNAME__`): https://www.virustotal.com/gui/file/__ZIPHASH__
- VirusTotal (`amd_fidelityfx_upscaler_dx12.dll`): https://www.virustotal.com/gui/file/__DLLHASH__
