# NoExcuse-SR __TAG__ — RDNA 4 FP8-Derived Per-Channel INT8 + HW WMMA Super Resolution for RDNA 3

**First official release of NoExcuse-SR** for AMD Radeon RX 7000 Series (RDNA 3 / `gfx11xx`).

> **Zero Proprietary AMD Blobs:** This release package contains **only** open/source-available local tools and the lock-free proxy DLL. On first run, `install_game.bat` compiles all **192 RDNA 3 INT8 + Hardware WMMA shaders** locally on your PC from your own official AMD FSR `4.1.2.4555` `amd_fidelityfx_upscaler_dx12.dll`.

---

## Highlights
- **Higher Image Fidelity vs Stock RDNA 3 `FSR4-i8` (Exact RDNA 4 FP8 Ground Truth, RX 7800 XT):**
  - **Quality (`1.5×`, Model B):** **`+1.06 dB`** average across 7/7 scenes (`MaxErr -22.0%`)
  - **Performance (`2.0×`, Model B):** **`+1.56 dB`** average across 7/7 scenes (**`MoireHF +4.81 dB`** — 3× less fine-texture/fence shimmer!)
  - **Ultra Performance (`3.0×`, Model A):** Dedicated RDNA 4 `Model A` calibration & automatic `>= 2.985×` (`!DRS`) routing
- **Faster on RDNA 3 (`+8.6%` to `+25.4%` on RX 7800 XT):**
  - **1440p Quality:** `2.07 ms → 1.74 ms` (**`+16.1%`**)
  - **1440p Native AA:** `2.41 ms → 1.81 ms` (**`+25.0%`**)
  - **UW 3440×1440 Quality:** `2.80 ms → 2.15 ms` (**`+23.4%`**)
  - **4K Performance:** `4.48 ms → 3.35 ms` (**`+25.4%`**, `-1.14 ms`)
  - **Cyberpunk 2077 v2.51 (`1440p FSR 4 Balanced + RT Psycho`):** `54.50 → 55.57 FPS` (`-0.35 ms/frame`, Min `46.92 → 47.68`, Max `66.83 → 68.45`)
- **100% Real-Game Flag Coverage & Lock-Free Safety:**
  - All 192 shader permutations (`SDR`, `HDR`, `sRGB`, `PQ/HDR10`, `NON_LINEAR`, `UE5 DEPTH_INV|DISP_RES_MV|DEPTH_INF|DRS|RCAS`, Bucket A `<=1080p`, Bucket B `1440p–4K`, Model B + Model A `3×`).
  - Lock-free D3D12 hook & `ffxDispatch` fast path + atomic `14/14` / `0/14` Stock rollback guard.
  - 100% compatible alongside [NoExcuse-FG](https://github.com/versodv/noexcuse-fg).

---

## Quick Install
1. Extract `__ZIPNAME__` to a folder.
2. Run `install_game.bat` and enter your game's binary folder (e.g. `D:\Cyberpunk2077\bin\x64`).
   - If your game ships an older FSR 4.1.1 DLL, pass your local official `4.1.2.4555` DLL via:
     `powershell -ExecutionPolicy Bypass -File .\install_game.ps1 -GameDir "<game_dir>" -OfficialDll "<path\to\4.1.2.4555\amd_fidelityfx_upscaler_dx12.dll>"`
3. Verify `%LOCALAPPDATA%\FSR412_RDNA3_Opt\fsr412_rdna3_opt.log` shows `patched 14 optimized RDNA 3 shaders (0 missed)`.

---

## Checksums (`SHA-256`)
- `__ZIPNAME__`: `__ZIPHASH__`
- `amd_fidelityfx_upscaler_dx12.dll`: `__DLLHASH__`
