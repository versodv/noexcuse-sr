# NoExcuse-SR __TAG__ — Full RDNA 2 (`RX 6000`) & RDNA 3 (`RX 7000`) Support

**NoExcuse-SR __TAG__** brings full automatic **AMD RDNA 2 (`RX 6000` / `680M` / Steam Deck / Raphael iGPU)** support alongside **RDNA 3 (`RX 7000` / `780M` / `890M`)** in a single auto-detecting transpiler and lock-free proxy DLL!

> **Zero Proprietary AMD Blobs:** This release package contains **only** local tools and the lock-free proxy DLL. On first run, `install_game.bat` auto-detects your GPU (RDNA 2 or RDNA 3) and compiles all **192 RDNA 4 FP8-derived INT8 shaders** locally from your own official AMD FSR `4.1.2.4555` `amd_fidelityfx_upscaler_dx12.dll`.

---

## What's New in __TAG__ (RDNA 2 Support)
- **Full Native RDNA 2 (`FSR4_Int8_Navi2`) Backend — Zero WMMA, Zero `AmdExt`, Zero `alloca`:**
  - **Automatic RDNA 2 Detection:** Detects RDNA 2 GPUs via DXGI `DeviceId` (`Navi 21/22/23/24` dGPUs + RDNA 2 iGPUs) **and** double-checks captured stock `pass11` threadgroup topology (`NumThreads=(8,4,1)`) as a foolproof fallback for unlisted PCI IDs. Also supports explicit `--rdna2` flag.
  - **Eliminates AMD's Navi2 `alloca` Scratch Spills & Zero-LDS Bottlenecks:** All **14/14 passes** compile with **`alloca = 0`** and **`AmdExt = 0`** (`cs_6_6` native `dot4add_i8packed`, `WaveSize(64)`).
  - **New Wave64 DP4A `pass6` (`0 WMMA`):** Replaces AMD's `alloca=2` Navi2 `pass6` (`106 KB → 52 KB`, `-41%` faster on RX 7800 XT).
  - **New Wave64 DP4A + 9 KB Dual-Reuse LDS `postpass` (`0 WMMA`):** Caches both the `18×18` `ScratchBuffer` input tile and the LR log-color tile in LDS (stock Navi2 uses `0 LDS`), with pre-folded `exp2` constants and full `LINEAR`/`NON_LINEAR`/`sRGB`/`PQ` support (`-35%` faster on RX 7800 XT).
  - **Native `NumThreads=(8,4,1)` `pass11`:** Matches AMD's Navi2 2D dispatch `(ceil(W/8), ceil(H/4), 1)` with **0 `cbuffer` refs** and **0 diffBytes** GPU-verified bit-exactness across a 24 MB `ScratchBuffer` test.
  - **Untouched D3D12 Root Signatures on RDNA 2:** `proxy_dll.cpp` checks `FLAG_NEEDS_AMD_EXT_UAV` at cache load and bypasses `hkCreateRootSig` completely on RDNA 2 caches (`arch=RDNA2(DP4A)`).
- **Same RDNA 4 FP8-Derived Quality Breakthrough on Both RDNA 2 & RDNA 3:**
  - **Quality (`1.5×`, Model B):** **`+1.06 dB`** average across 7/7 scenes vs Exact RDNA 4 FP8 GT (`MaxErr -22.0%`)
  - **Performance (`2.0×`, Model B):** **`+1.60 dB`** average across 7/7 scenes (**`MoireHF +4.81 dB`** — 3× less fine-texture/fence shimmer!)
  - **Ultra Performance (`3.0×`, Model A):** Dedicated RDNA 4 `Model A` calibration & automatic `>= 2.985×` (`!DRS`) routing

---

## Verified Live GPU Benchmarks (`RX 7800 XT`)
- **RDNA 3 (`RX 7800 XT`, Hybrid WMMA + Wave64 DP4A):**
  - **1440p Quality:** `2.07 ms → 1.74 ms` (**`+16.1%`**)
  - **1440p Native AA:** `2.41 ms → 1.81 ms` (**`+25.0%`**)
  - **4K Performance:** `4.48 ms → 3.35 ms` (**`+25.4%`**, `-1.14 ms`)
  - **Cyberpunk 2077 v2.51 (`1440p FSR 4 Balanced + RT Psycho`):** `54.50 → 55.57 FPS` (`-0.35 ms/frame`, Min `46.92 → 47.68`, Max `66.83 → 68.45`)
- **RDNA 2 (`0-WMMA`, `0-AmdExt`, `0-alloca` path, verified end-to-end on RX 7800 XT):**
  - **24/24** real-world game flag configs (`14/14` patched, `0 missed`, `0 rollback`, `arch=RDNA2(DP4A)`).
  - **8/8** real AMD `4.1.2.4555` Navi2 DXIL layouts parsed + `pass11 (8,4,1)` **0 diffBytes** GPU bit-exact verified.
  - Per-pass timing (0-WMMA path vs Stock on RX 7800 XT): `pass6 -41%`, `postpass -35%`, `+13.4%` to `+35.6%` across all 9 modes. *(Physical RX 6000 series benchmarks from community testers welcome!)*

---

## Quick Install
1. Extract `__ZIPNAME__` to a folder.
2. Run `install_game.bat` and enter your game's binary folder (e.g. `D:\Cyberpunk2077\bin\x64`).
   - If your game ships an older FSR 4.1.1 DLL, pass your local official `4.1.2.4555` DLL via:
     `powershell -ExecutionPolicy Bypass -File .\install_game.ps1 -GameDir "<game_dir>" -OfficialDll "<path\to\4.1.2.4555\amd_fidelityfx_upscaler_dx12.dll>"`
3. Verify `%LOCALAPPDATA%\FSR412_RDNA3_Opt\fsr412_rdna3_opt.log` shows `patched 14 optimized shaders (arch=RDNA2|RDNA3, ..., 0 missed)`.

---

## Checksums (`SHA-256`)
- `__ZIPNAME__`: `__ZIPHASH__`
- `amd_fidelityfx_upscaler_dx12.dll`: `__DLLHASH__`
