#pragma once
// NoExcuse-SR: AMD RDNA 2 & RDNA 3/3.5 APU compatibility shim for official fsr412_core.dll
//
// Why this is needed:
// AMD's official amd_fidelityfx_upscaler_dx12.dll (FSR 4.1.2.4555) queries the AMD UMD
// (family, eRevId) via gdi32.dll!D3DKMTQueryAdapterInfo(KMTQAITYPE_UMDRIVERPRIVATE) inside
// its provider CanProvide() checks:
//   - ffxProvider_FSR4_Common     : family == 0x98 (RDNA 4 FP8)
//   - ffxProvider_FSR4_Int8       : family == 0x91 (Navi 3x dGPU) or (family == 0x96 && eRevId in [0xC0..0xCF])
//   - ffxProvider_FSR4_Int8_Navi2 : family == 0x8F && eRevId in [0x28..0x4F] (Navi 21/22/23/24 dGPU ONLY)
//   - ffxProvider_FSR4Lite_Int8   : family == 0x90 (Van Gogh) or (family == 0x96 && eRevId in [0x01..0x3F]) (10-pass Lite)
//   - ffxProvider_FSR3Upscale     : fallback to FSR 3.1.5 (0 FSR4 shaders!)
//
// As a result, RDNA 2 APUs like Radeon 680M / 660M (Rembrandt, DeviceId 0x1681/0x164D, family 0x92),
// Raphael (0x164E, family 0x95), and Mendocino (0x1506, family 0x97) silently fall back to FSR 3.1.5,
// while Van Gogh (Steam Deck, 0x90) and RDNA 3/3.5 APUs (780M/890M, 0x96 eRevId < 0xC0) route to the
// 10-pass FSR4Lite_Int8 model instead of the full 14-pass FSR 4.1.2 INT8 model.
//
// All of these APUs have full RDNA 2 / RDNA 3+ SM 6.6 Wave64 + DP4A + FP16 hardware support and run
// NoExcuse-SR's 0-WMMA, 0-AmdExt shaders natively. By hooking ONLY fsr412_core.dll's own PE IAT slot
// for KERNEL32.dll!GetProcAddress -> D3DKMTQueryAdapterInfo, we remap only those AMD APU families
// to Navi 21 (family=0x8F, eRevId=0x28) so fsr412_core.dll selects ffxProvider_FSR4_Int8_Navi2
// (full 14-pass, 0-WMMA, 0-AmdExt) in both fsr412_transpiler.exe and the runtime proxy DLL.
// RDNA 4 (0x98+), RDNA 3 dGPUs (0x91), Strix Halo (0x96/0xC0..0xCF), RDNA 2 dGPUs (0x8F),
// RDNA 1 (<0x28), and older GPUs (<0x8F) are NEVER modified.

#include <windows.h>
#include <cstdint>
#include <cstring>
#include <atomic>

namespace noexcuse_apu {

struct D3dkmtQueryAdapterInfoMin {
    UINT  hAdapter;
    UINT  Type;
    VOID* pPrivateDriverData;
    UINT  PrivateDriverDataSize;
};

using PFN_D3DKMTQueryAdapterInfo = LONG (WINAPI *)(const D3dkmtQueryAdapterInfoMin*);
using LogCallback = void (*)(uint16_t deviceId, uint32_t origFamily, uint32_t origRevId);

inline std::atomic<PFN_D3DKMTQueryAdapterInfo>& realD3dkmtQuery() {
    static std::atomic<PFN_D3DKMTQueryAdapterInfo> fn{nullptr};
    return fn;
}

inline std::atomic<LogCallback>& logCallback() {
    static std::atomic<LogCallback> cb{nullptr};
    return cb;
}

inline std::atomic<bool>& forceNavi2Flag() {
    static std::atomic<bool> fl{false};
    return fl;
}

inline std::atomic<bool>& remappedAnyFlag() {
    static std::atomic<bool> fl{false};
    return fl;
}

inline bool needsNavi2Compat(uint32_t family, uint32_t eRevId, uint16_t deviceId) {
    // Never touch RDNA 4 (Navi 4x) or newer architectures
    if (family >= 0x98u) return false;
    if (deviceId >= 0x7550u && deviceId <= 0x759Fu) return false;

    if (forceNavi2Flag().load(std::memory_order_relaxed)) {
        // Explicit test/override mode (still never touches RDNA 4 or pre-RDNA 2)
        if (family >= 0x8Fu) return true;
    }

    // Never touch pre-RDNA 2 (Vega/Polaris/GCN) or Navi 1x/2x dGPUs (0x8F) or Navi 3x dGPUs (0x91)
    if (family < 0x8Fu || family == 0x8Fu || family == 0x91u) return false;
    // Never touch Strix Halo (0x96, eRevId 0xC0..0xCF), already natively supported by FSR4_Int8
    if (family == 0x96u && eRevId >= 0xC0u && eRevId <= 0xCFu) return false;

    // RDNA 2 & RDNA 3/3.5 APUs:
    //   0x90 = Van Gogh (Steam Deck)
    //   0x92 = Yellow Carp / Rembrandt (Radeon 680M / 660M)
    //   0x94 = Phoenix / GC 11.0.1 (780M / 760M / Z1 Extreme)
    //   0x95 = Raphael (Ryzen 7000 iGPU)
    //   0x96 = Phoenix / Hawk Point / Strix Point (eRevId < 0xC0)
    //   0x97 = Mendocino
    if (family == 0x90u || family == 0x92u || family == 0x94u ||
        family == 0x95u || family == 0x96u || family == 0x97u) {
        return true;
    }

    // Fallback by known RDNA 2 APU DeviceIds in case a driver reports an unexpected family ID
    if (deviceId == 0x1681u || deviceId == 0x164Du || deviceId == 0x163Fu ||
        deviceId == 0x1435u || deviceId == 0x1506u || deviceId == 0x164Eu) {
        return true;
    }

    return false;
}

inline LONG WINAPI hkD3DKMTQueryAdapterInfo(const D3dkmtQueryAdapterInfoMin* pData) {
    auto orig = realD3dkmtQuery().load(std::memory_order_acquire);
    if (!orig) return static_cast<LONG>(0xC0000001L); // STATUS_UNSUCCESSFUL
    LONG status = orig(pData);
    // Only inspect successful KMTQAITYPE_UMDRIVERPRIVATE (Type == 0) queries
    if (status < 0 || !pData || pData->Type != 0u || !pData->pPrivateDriverData) {
        return status;
    }

    auto* buf = static_cast<uint8_t*>(pData->pPrivateDriverData);
    const size_t sz = static_cast<size_t>(pData->PrivateDriverDataSize);

    // Modern Adrenalin multi-adapter UMD private struct (>= 0x4360 bytes)
    if (sz >= 0x4360u) {
        uint32_t count = 0;
        memcpy(&count, buf + 0x08u, sizeof(count));
        if (count > 4u) count = 4u;
        for (uint32_t i = 0; i < count; ++i) {
            const size_t famOff = 0x1364u + static_cast<size_t>(i) * 0x3A00u;
            const size_t revOff = 0x1368u + static_cast<size_t>(i) * 0x3A00u;
            if (revOff + sizeof(uint32_t) > sz) break;
            uint16_t vendorId = 0, deviceId = 0;
            uint32_t family = 0, eRevId = 0;
            memcpy(&vendorId, buf + 0x0Cu + static_cast<size_t>(i) * 2u, sizeof(vendorId));
            memcpy(&deviceId, buf + 0x14u + static_cast<size_t>(i) * 2u, sizeof(deviceId));
            memcpy(&family, buf + famOff, sizeof(family));
            memcpy(&eRevId, buf + revOff, sizeof(eRevId));
            if (vendorId == 0x1002u && needsNavi2Compat(family, eRevId, deviceId)) {
                const uint32_t navi2Fam = 0x8Fu;
                const uint32_t navi2Rev = 0x28u;
                memcpy(buf + famOff, &navi2Fam, sizeof(navi2Fam));
                memcpy(buf + revOff, &navi2Rev, sizeof(navi2Rev));
                if (!remappedAnyFlag().exchange(true, std::memory_order_acq_rel)) {
                    if (auto cb = logCallback().load(std::memory_order_acquire)) {
                        cb(deviceId, family, eRevId);
                    }
                }
            }
        }
    } else if (sz == 0x260u) {
        // Legacy single-adapter UMD private struct (0x260 bytes)
        uint32_t family = 0, eRevId = 0;
        memcpy(&family, buf + 0x30u, sizeof(family));
        memcpy(&eRevId, buf + 0x34u, sizeof(eRevId));
        if (needsNavi2Compat(family, eRevId, 0u)) {
            const uint32_t navi2Fam = 0x8Fu;
            const uint32_t navi2Rev = 0x28u;
            memcpy(buf + 0x30u, &navi2Fam, sizeof(navi2Fam));
            memcpy(buf + 0x34u, &navi2Rev, sizeof(navi2Rev));
            if (!remappedAnyFlag().exchange(true, std::memory_order_acq_rel)) {
                if (auto cb = logCallback().load(std::memory_order_acquire)) {
                    cb(0u, family, eRevId);
                }
            }
        }
    }

    return status;
}

inline FARPROC WINAPI hkGetProcAddressForCore(HMODULE hModule, LPCSTR lpProcName) {
    FARPROC res = ::GetProcAddress(hModule, lpProcName);
    if (res && (reinterpret_cast<uintptr_t>(lpProcName) >> 16) != 0 &&
        strcmp(lpProcName, "D3DKMTQueryAdapterInfo") == 0) {
        realD3dkmtQuery().store(reinterpret_cast<PFN_D3DKMTQueryAdapterInfo>(res), std::memory_order_release);
        return reinterpret_cast<FARPROC>(&hkD3DKMTQueryAdapterInfo);
    }
    return res;
}

// Patches ONLY hCoreDll's own PE64 IAT entry for KERNEL32.dll!GetProcAddress.
// Returns true if patched (or already patched). Safe to call multiple times.
inline bool installCoreApuCompat(HMODULE hCoreDll, LogCallback cb = nullptr, bool forceNavi2 = false) {
    if (cb) logCallback().store(cb, std::memory_order_release);
    if (forceNavi2) forceNavi2Flag().store(true, std::memory_order_release);
    if (!hCoreDll) return false;

    auto* base = reinterpret_cast<uint8_t*>(hCoreDll);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return false;
    }

    const auto& impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0 || impDir.Size == 0) return false;

    const auto* imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + impDir.VirtualAddress);
    for (; imp->Name != 0; ++imp) {
        const char* modName = reinterpret_cast<const char*>(base + imp->Name);
        if (_stricmp(modName, "KERNEL32.dll") != 0) continue;

        const auto* origThunk = reinterpret_cast<const IMAGE_THUNK_DATA64*>(
            base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imp->FirstThunk);

        for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL64(origThunk->u1.Ordinal)) continue;
            const auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
            if (strcmp(reinterpret_cast<const char*>(ibn->Name), "GetProcAddress") == 0) {
                void** slot = reinterpret_cast<void**>(&iatThunk->u1.Function);
                if (*slot == reinterpret_cast<void*>(&hkGetProcAddressForCore)) return true;
                DWORD oldProt = 0;
                if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
                InterlockedExchangePointer(slot, reinterpret_cast<void*>(&hkGetProcAddressForCore));
                if (oldProt != PAGE_READWRITE) {
                    VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
                }
                return true;
            }
        }
    }
    return false;
}

} // namespace noexcuse_apu
