# NoExcuse-SR __TAG__ — Hybrid FP16+INT8 & Unified 0-WMMA Super Resolution (RDNA 2 & RDNA 3)

**NoExcuse-SR __TAG__** upgrades the entire pipeline to a **Hybrid FP16+INT8** architecture that delivers **both higher image quality and significantly lower latency** across all 9 tested modes — while unifying **AMD RDNA 2 (`RX 6000` / `680M`)** and **RDNA 3 (`RX 7000` / `780M` / `890M`)** onto a single **0-WMMA, 0-`AmdExt`, 0-`alloca`** backend!

> **Zero Proprietary AMD Blobs:** This release package contains **only** local tools and the lock-free proxy DLL. On first run, `install_game.bat` compiles all **192 Hybrid FP16+INT8 shaders** locally from your own official AMD FSR `4.1.2.4555` `amd_fidelityfx_upscaler_dx12.dll`.

---

## What's New in __TAG__
- **VGPR-Diet Full Internal-FP16 `postpass` (`Wave64 dot2add`, `51.2 TFLOPS` on RX 7800 XT):**
  - Keeps `W1, W2, W3, W4` completely unquantized in native FP16 (`v_dot2_f32_f16`, `1.91×` Wave64 INT8 `dot4` throughput on RDNA 3) with power-of-2 exponent boosting (`G1=64`) for zero FP16 subnormal loss.
  - **3-Stage VGPR Diet (`-32 VGPRs`):** Early `rw_recurrent_0` write before the color LDS barrier (`-16 VGPR`), `half4` kernel packing across the barrier (`-8 VGPR`), and two-half streamed `W2→W3` accumulation (`-8 VGPR`) — slashing `postpass` from `0.3787 ms` (Stock) and `0.3053 ms` (v1.x WMMA) down to **`0.2522 ms` (`-33.4%`)**!
- **`9.1 KB` `half3`-Packed Dual-Reuse Color LDS (Native AA `1.0×` Breakthrough):**
  - Packs cached LR log-color tiles as `half3` (`2 uint`/px instead of `3 uint`/px), cutting color LDS reads by **33%** while fitting Native AA's full `34×34 = 1156` LR pixel tile inside `9.1 KB` LDS (`sMem[2336]`, zero occupancy drop!).
  - Boosts **`1080p Native AA`** to **`0.974 ms (+28.93%)`** and **`1440p Native AA`** to **`1.685 ms (+29.17%, -0.694 ms)`**!
- **Unified 0-WMMA, 0-`AmdExt`, 0-`alloca` Architecture (RDNA 2 + RDNA 3):**
  - Live RX 7800 XT benchmarking proved Wave64 DP4A `pass6` (`0.024 ms`, `-40%` vs Stock) and Wave64 FP16 `dot2add` `postpass` (`0.252 ms`) beat both INT8 WMMA and hardware FP16 WMMA (`v_wmma_f32_16x16x16_f16`: `0.386 ms` due to `ds_bpermute` + `pk2` overhead).
  - Eliminates D3D12 Root Signature `AmdExt` UAV injection completely (`FLAG_NEEDS_AMD_EXT_UAV = 0/192`).

---

## Verified Live RX 7800 XT Benchmarks (`__TAG__`)

### Image Fidelity vs Exact RDNA 4 FP8 Ground Truth (7 Scenes, Frame 2)
- **Quality (`1.5×`, Model B):** `39.75 dB →` **`41.06 dB`** (**`+1.31 dB`**, 7/7 wins, `MaxErr -22.4%`, up from `40.81 dB` in v1.x)
- **Performance (`2.0×`, Model B):** `39.46 dB →` **`41.36 dB`** (**`+1.89 dB`**, 7/7 wins, **`MoireHF +5.40 dB`**, up from `41.03 dB` in v1.x)
- **Ultra Performance (`3.0×`, Model A):** `36.88 dB →` **`36.99 dB`** (**`+0.11 dB`**, first time beating Stock on `3×` Model A! `DarkFog +4.01 dB`, `MoireHF +1.61 dB`)
- **24 Real-World Game Flags (`verify_all_flags_proxy.exe`):** **24/24 PASS** (`14/14` patched, `0 missed`, `0 rollback`)

### End-to-End Speed (`bench_proxy.exe`, `30 warm + 50 meas` median)
- **Raw Compute Sum (`1440p Quality`, `prof_ne_cli.exe`):** `1.7278 ms →` **`1.4656 ms`** (**`-0.2621 ms`, `+15.17%`**)
- **720p Quality:** `0.6601 → 0.5740 ms` (**`+13.05%`**)
- **1080p Native AA:** `1.3708 → 0.9743 ms` (**`+28.93%`**, `-0.397 ms`)
- **1080p Quality:** `1.1155 → 0.9066 ms` (**`+18.73%`**, `-0.209 ms`)
- **1440p Native AA:** `2.3790 → 1.6850 ms` (**`+29.17%`**, `-0.694 ms`)
- **1440p Quality:** `2.0344 → 1.5872 ms` (**`+21.98%`**, `-0.447 ms`)
- **1440p Balanced:** `1.9834 → 1.5754 ms` (**`+20.57%`**, `-0.408 ms`)
- **1440p Performance:** `1.9337 → 1.5616 ms` (**`+19.24%`**, `-0.372 ms`)
- **UW 3440×1440 Quality:** `2.8290 → 2.1111 ms` (**`+25.38%`**, `-0.718 ms`)
- **4K Performance:** `4.5648 → 3.5892 ms` (**`+21.37%`**, `-0.976 ms`)

---

## Quick Install
1. Extract `__ZIPNAME__` to a folder.
2. Run `install_game.bat` and enter your game's binary folder (e.g. `D:\Cyberpunk2077\bin\x64`).
   - If your game ships an older FSR 4.1.1 DLL, pass your local official `4.1.2.4555` DLL via:
     `powershell -ExecutionPolicy Bypass -File .\install_game.ps1 -GameDir "<game_dir>" -OfficialDll "<path\to\4.1.2.4555\amd_fidelityfx_upscaler_dx12.dll>"`
3. Verify `%LOCALAPPDATA%\FSR412_RDNA3_Opt\fsr412_rdna3_opt.log` shows `patched 14 optimized shaders (..., 0 missed)`.

---

## Checksums (`SHA-256`)
- `__ZIPNAME__`: `__ZIPHASH__`
- `amd_fidelityfx_upscaler_dx12.dll`: `__DLLHASH__`
