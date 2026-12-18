# NoExcuse-SR __TAG__ — GPTQ Calibration, Faster `postpass` / `FSR4-` Loader & Live Pre-HUD RCAS Sharpness

NoExcuse-SR __TAG__ delivers **0.000 ms GPU-cost GPTQ Hessian calibration** across all 32 U-Net conv layers (pushing `FSR4+` Performance `+0.68 dB` and Ultra Performance `+0.67 dB` ahead of `v2.1.1`, beating Stock AMD 4.1.2 across every single preset), **faster and cleaner `postpass` / `FSR4-` shaders** (`−72%` ScratchBuffer loads + direct `half2` 3:1 expansion, `−2%` to `−3%` `FSR4-` GPU time), and a **live pre-HUD FSR RCAS Sharpness override** (`Auto / Off / 10%–100%`) controllable from `[Home]` and saved to `noexcuse_sr.ini`.

> [!CAUTION]
> **Single-Player Games Only:** Do not use NoExcuse-SR in online or multiplayer games protected by Anti-Cheat (EAC, BattlEye, Ricochet, Vanguard, VAC, etc.).

> [!IMPORTANT]
> **Zero Proprietary AMD Blobs:** This release archive contains only local build/install tools and the lock-free proxy DLL. On first run, `install_game.bat` locates your official AMD FSR `4.1.2.4555` DLL (or downloads the official AMD FidelityFX SDK v2.4.0 with 1 click) and compiles all 384 unified shaders (192 `FSR4+` + 192 `FSR4-`) locally once into `%LOCALAPPDATA%\FSR412_RDNA3_Opt\`.

> [!NOTE]
> **Upgrading from v2.1.0 / v2.1.1:** Because __TAG__ upgrades the compiled shader pack (GPTQ weights + optimized `postpass` + `FSR4-` `10×18` loader), `install_game.bat` automatically rebuilds your shared `%LOCALAPPDATA%` 384-shader cache once (~1–2 min). For unified `[Home]` menu control of both `SR Mode` and **`RCAS` Sharpness**, pair with [NoExcuse-FG v1.5.7.5+](https://github.com/versodv/noexcuse-fg/releases/latest).

---

## What's New in __TAG__ (vs v2.1.1)

### 1. Zero-GPU-Cost GPTQ Hessian Calibration (`src/noexcuse_fp8_gen.h`, `src/fsr412_transpiler.cpp`)
- **Per-Layer Hessian-Weighted Q3 + Cholesky GPTQ (`H = X Xᵀ + 0.05·diag_mean·I`):** Applied across all 32 conv layers (`pass1..12`, `p3_dn`, `p6_dn`) with **0.000 ms GPU overhead** and only `+1.7 s` one-time CPU calibration time.
- **Dedicated `FSR4-` Model B Spatial-Stride Calibration:** Uses channel-only `1×1` GPTQ (`w2/w3`) + clean spatial `Q3` on `3×3 w1` / `2×2 dn` for `FSR4-` Model B (`1.5×`/`2.0×`) so horizontal high-frequency scenes (`MoireHF`, thin wires) improve cleanly (`+0.23 dB` Quality, `+0.12 dB` Performance), while preserving full GPTQ on `FSR4-` Model A (`+0.69 dB` Ultra Performance) and all `FSR4+` passes.

### 2. Faster & Cleaner `postpass` and `FSR4-` (`:HW`) Loader (`src/noexcuse_fp8_gen.h`)
- **72% Fewer `FSR4-` `postpass:HW` Memory Loads + Direct `half2` 3:1 Upsampling:** Replaced `648` per-tile `ScratchBuffer.Load4` reads + intermediate `pack_clamp_s8` loss with a `10×18` (`180` loads, `−72.2%`) LDS loader and direct `half2` 3:1 interpolation (`alloca=0`), cutting `FSR4-` GPU time by **−1.7% to −3.0%** while improving static PSNR (`+0.46 dB`) and cutting `MaxErr` by **−10.7%**.
- **NaN-Safe `tanh` & `groupshared uint2` LDS:** Replaced `(e2 - 1)/(e2 + 1)` with `1 - 2·rcp(exp2(kp.x) + 1)` (eliminating `±Inf` NaN risk) and widened color/feature LDS accesses to `uint2` (`ds_load_b64`).

### 3. Live Pre-HUD FSR RCAS Sharpness Override (`src/proxy_dll.cpp`, `src/proxy_dll.def`, `src/sr_overlay.h`)
- **Pre-HUD Sharpness Control (`Auto / Off / 10%–100%`):** Intercepts `ffxDispatchDescUpscale::enableSharpening` and `sharpness` cleanly before HUD rendering — ideal for games that lock RCAS to 100% or omit a sharpening slider.
- **Live Detection, Persistence & Interop:** Automatically logs and displays what RCAS percentage the game natively sends (`Auto (Game: 100%)`), persists user settings to `noexcuse_sr.ini` (`Sharpness=Auto|Off|10..100`) on a background thread, adds a `RCAS` row to the standalone `[Home]` overlay, and exports `NoExcuseSR_GetSharpness` / `NoExcuseSR_SetSharpness` / `NoExcuseSR_GetGameSharpness` for [NoExcuse-FG v1.5.7.5+](https://github.com/versodv/noexcuse-fg/releases/latest).

---

## Verification Summary (__TAG__, Live RX 7800 XT)

| Verification Suite | Scope | Result |
| :--- | :--- | :--- |
| Exact 9-Tap Bicubic RDNA 4 FP8 GT (`512×288`, 7 Scenes) | `FSR4+`: Q `57.76` (**+0.67 dB** vs Stock), P `56.61` (**+0.42 dB** vs Stock, **+0.68 dB** vs v2.1.1), UP `52.43` (**+1.60 dB** vs Stock, **+0.67 dB** vs v2.1.1); `FSR4-`: Q `53.62`, P `53.35`, UP `47.32` (**+0.69 dB** vs v2.1.1) | **PASS** |
| Interleaved GPU Timing (`1440p Q / NativeAA / 4K P`) | `FSR4+`: `1.389 / 1.464 / 3.002 ms`; `FSR4-`: `0.974 / 1.021 / 2.103 ms` (**−1.5% to −3.0%** vs v2.1.1) | **PASS** |
| Live Pre-HUD RCAS Override (`verify_rcas_live.exe`) | Modular + Standalone single-DLL: game `OFF`/`80%` detect, live `80%` force & `OFF` suppress, `BadPixels=0`, `devRem=0x0` | **PASS** |
| Modular, Monolithic & 11-Flag Coverage | `ALL_SR_TESTS_PASSED` on Modular, Monolithic (`amd_fidelityfx_dx12.dll` + FG passthrough), and Standalone Single-DLL; 11/11 flag combos `Bad=0` | **PASS** |
| Binary Dependency & Version Audit | `objdump -p` zero-MinGW audit (3/3 binaries) + `FileVersion=4.1.2.4555` / `ProductVersion=2.1.2` | **AUDIT PASS** |

---

## Quick Install & Upgrading
1. Extract `__ZIPNAME__` to any folder.
2. Double-click `install_game.bat` (or drag your game folder onto it) and select your game from the detected list.
   - To pair with Frame Generation + unified `SR Mode` & `RCAS` rows in one `[Home]` menu, install [NoExcuse-FG v1.5.7.5+](https://github.com/versodv/noexcuse-fg/releases/latest) in the same folder.
   - Use `uninstall_game.bat` anytime to restore original game files.
3. Launch the game and press `Home` to switch `FSR4+ / FSR4-` and adjust pre-HUD `RCAS` sharpness live.

---

## Checksums (`SHA-256`) & VirusTotal
- `__ZIPNAME__`: `__ZIPHASH__`
- `amd_fidelityfx_upscaler_dx12.dll`: `__DLLHASH__`
- VirusTotal (`__ZIPNAME__`): https://www.virustotal.com/gui/file/__ZIPHASH__
- VirusTotal (`amd_fidelityfx_upscaler_dx12.dll`): https://www.virustotal.com/gui/file/__DLLHASH__
