# NoExcuse-SR __TAG__ — Versioned Generic Menu C ABI v1 (`NoExcuseSR_Menu*`)

NoExcuse-SR __TAG__ introduces a **versioned, self-sized, data-driven menu C ABI (`v1`)** (`NoExcuseSR_MenuGetCount`, `NoExcuseSR_MenuGetRow`, `NoExcuseSR_MenuAction`) so future NoExcuse-SR updates that add, remove, rename, or modify `[Home]` menu rows and tooltips **no longer require updating NoExcuse-FG**. All shader packs (`v2.1.2`) and legacy `NoExcuseSR_*` exports remain 100% unchanged and compatible.

> [!CAUTION]
> **Single-Player Games Only:** Do not use NoExcuse-SR in online or multiplayer games protected by Anti-Cheat (EAC, BattlEye, Ricochet, Vanguard, VAC, etc.).

> [!IMPORTANT]
> **Zero Proprietary AMD Blobs:** This release archive contains only local build/install tools and the lock-free proxy DLL. On first run, `install_game.bat` locates your official AMD FSR `4.1.2.4555` DLL (or downloads the official AMD FidelityFX SDK v2.4.0 with 1 click) and compiles all 384 unified shaders (192 `FSR4+` + 192 `FSR4-`) locally once into `%LOCALAPPDATA%\FSR412_RDNA3_Opt\`.

> [!NOTE]
> **Upgrading from v2.1.2:** Zero shader changes — `install_game.bat` reuses your existing `v2.1.2` `%LOCALAPPDATA%` 384-shader cache immediately with zero recompilation wait. For decoupled unified `[Home]` menu hosting, pair with [NoExcuse-FG v1.5.7.7+](https://github.com/versodv/noexcuse-fg/releases/latest) (older `NoExcuse-FG v1.5.7.2–v1.5.7.6` builds remain fully supported via legacy exports).

---

## What's New in __TAG__ (vs v2.1.2)

### 1. Versioned Data-Driven Menu C ABI v1 (`src/proxy_dll.cpp`, `src/proxy_dll.def`)
- **Self-Sized `NoExcuseMenuRowV1` POD (`272 B`):** Defines `SEGMENTS` (2–4 pills), `STEPPER` (`[-]` `[value]` `[+]` + optional reset pill), and `TOGGLE` controls (`NE_SR_MENU_MAX_ROWS = 6`), with dynamic hover tooltips, accents, and toast flags owned directly by NoExcuse-SR.
- **3 New Exports:**
  - `NoExcuseSR_MenuGetCount()` — returns active SR row count (`SR Mode` + `RCAS`).
  - `NoExcuseSR_MenuGetRow(index, hoverSub, outRow)` — populates `NoExcuseMenuRowV1` after validating `structSize == 272`.
  - `NoExcuseSR_MenuAction(index, action, param)` — handles `LEFT`, `RIGHT`, `ENTER`, `RESET`, `SELECT_OPT`, and `DIGIT` actions live.
- **Full Backwards Compatibility:** All 7 existing `NoExcuseSR_*` exports (`HasTurbo`, `GetMode`, `SetMode`, `IsActive`, `GetSharpness`, `SetSharpness`, `GetGameSharpness`) remain intact.

---

## Verification Summary (__TAG__, Live RX 7800 XT)

| Verification Suite | Scope | Result |
| :--- | :--- | :--- |
| SR↔FG Menu ABI v1 Smoke Test (`test_sr_fg_menu_abi.cpp`) | `MenuGetCount()=2`, `structSize=272` check, live `RCAS` `RIGHT`/`RESET`, 3 synthetic rows rendered | **PASS** |
| Binary Dependency & Export Audit | `objdump -p` zero-MinGW audit (3/3 binaries), 15 exports (5 `ffx*` + 7 legacy + 3 `Menu*`), `FileVersion=4.1.2.4555` / `ProductVersion=2.1.3` | **AUDIT PASS** |
| Shader Pack & GPU Performance | Unchanged from `v2.1.2` (0.00 ms GPU delta, zero shader recompilation) | **UNCHANGED** |

---

## Quick Install & Upgrading
1. Extract `__ZIPNAME__` to any folder.
2. Double-click `install_game.bat` (or drag your game folder onto it) and select your game from the detected list.
   - To pair with Frame Generation + decoupled unified `[Home]` menu hosting, install [NoExcuse-FG v1.5.7.7+](https://github.com/versodv/noexcuse-fg/releases/latest) in the same folder.
   - Use `uninstall_game.bat` anytime to restore original game files.
3. Launch the game and press `Home` to switch `FSR4+ / FSR4-` and adjust pre-HUD `RCAS` sharpness live.

---

## Checksums (`SHA-256`) & VirusTotal
- `__ZIPNAME__`: `__ZIPHASH__`
- `amd_fidelityfx_upscaler_dx12.dll`: `__DLLHASH__`
- VirusTotal (`__ZIPNAME__`): https://www.virustotal.com/gui/file/__ZIPHASH__
- VirusTotal (`amd_fidelityfx_upscaler_dx12.dll`): https://www.virustotal.com/gui/file/__DLLHASH__
