// Personal Single-DLL Packer for FSR 4.1.2 RDNA 3 Lossless Optimizer
// Embeds fsr412_rdna3_opt.bin (RCDATA 101), the local official amd_fidelityfx_upscaler_dx12.dll (RCDATA 102),
// and clones RT_VERSION (4.1.2.4555) into a single standalone drop-in amd_fidelityfx_upscaler_dx12.dll.
// For personal local use only; never redistribute the packed output DLL.

#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <vector>
#include <string>
#include <fstream>

static constexpr WORD kResIdOptBin  = 101;
static constexpr WORD kResIdOrigDll = 102;

static bool readAllBytes(const wchar_t* path, std::vector<uint8_t>& out) {
    HANDLE hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(hf, &sz) || sz.QuadPart <= 0) { CloseHandle(hf); return false; }
    out.resize(static_cast<size_t>(sz.QuadPart));
    size_t got = 0;
    while (got < out.size()) {
        DWORD chunk = static_cast<DWORD>((out.size() - got > 4u * 1024u * 1024u) ? (4u * 1024u * 1024u) : (out.size() - got));
        DWORD rd = 0;
        if (!ReadFile(hf, out.data() + got, chunk, &rd, nullptr) || rd == 0) { CloseHandle(hf); return false; }
        got += rd;
    }
    CloseHandle(hf);
    return true;
}

struct VersionCopyCtx {
    HANDLE hUpd = nullptr;
    int copied = 0;
};

static BOOL CALLBACK enumVerLangProc(HMODULE hMod, LPCWSTR lpType, LPCWSTR lpName, WORD wLang, LONG_PTR lParam) {
    auto* ctx = reinterpret_cast<VersionCopyCtx*>(lParam);
    HRSRC hRes = FindResourceExW(hMod, lpType, lpName, wLang);
    if (!hRes) return TRUE;
    DWORD sz = SizeofResource(hMod, hRes);
    HGLOBAL hMem = LoadResource(hMod, hRes);
    const void* p = hMem ? LockResource(hMem) : nullptr;
    if (p && sz > 0) {
        if (UpdateResourceW(ctx->hUpd, lpType, lpName, wLang, const_cast<void*>(p), sz)) {
            ++ctx->copied;
        }
    }
    return TRUE;
}

static BOOL CALLBACK enumVerNameProc(HMODULE hMod, LPCWSTR lpType, LPWSTR lpName, LONG_PTR lParam) {
    EnumResourceLanguagesW(hMod, lpType, lpName, enumVerLangProc, lParam);
    return TRUE;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 5) {
        fwprintf(stderr, L"Usage: pack_single_dll <base_proxy.dll> <official_orig.dll> <opt_cache.bin> <out_single.dll>\n");
        return 1;
    }
    const wchar_t* baseDll = argv[1];
    const wchar_t* origDll = argv[2];
    const wchar_t* optBin  = argv[3];
    const wchar_t* outDll  = argv[4];

    if (!CopyFileW(baseDll, outDll, FALSE)) {
        fwprintf(stderr, L"ERROR: CopyFileW failed (%lu)\n", GetLastError());
        return 1;
    }

    std::vector<uint8_t> binBytes, origBytes;
    if (!readAllBytes(optBin, binBytes)) {
        fwprintf(stderr, L"ERROR: Failed to read %ls\n", optBin);
        return 1;
    }
    if (!readAllBytes(origDll, origBytes)) {
        fwprintf(stderr, L"ERROR: Failed to read %ls\n", origDll);
        return 1;
    }

    HANDLE hUpd = BeginUpdateResourceW(outDll, FALSE);
    if (!hUpd) {
        fwprintf(stderr, L"ERROR: BeginUpdateResourceW failed (%lu)\n", GetLastError());
        return 1;
    }

    BOOL ok1 = UpdateResourceW(hUpd, RT_RCDATA, MAKEINTRESOURCEW(kResIdOptBin),
                               MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL),
                               binBytes.data(), static_cast<DWORD>(binBytes.size()));
    BOOL ok2 = UpdateResourceW(hUpd, RT_RCDATA, MAKEINTRESOURCEW(kResIdOrigDll),
                               MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL),
                               origBytes.data(), static_cast<DWORD>(origBytes.size()));
    if (!ok1 || !ok2) {
        fwprintf(stderr, L"ERROR: UpdateResourceW RCDATA failed (ok1=%d ok2=%d err=%lu)\n", ok1, ok2, GetLastError());
        EndUpdateResourceW(hUpd, TRUE);
        return 1;
    }

    // Clone RT_VERSION (4.1.2.4555) from official DLL so games & OptiScaler see exact version metadata
    VersionCopyCtx vctx{ hUpd, 0 };
    HMODULE hData = LoadLibraryExW(origDll, nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (hData) {
        EnumResourceNamesW(hData, RT_VERSION, enumVerNameProc, reinterpret_cast<LONG_PTR>(&vctx));
        FreeLibrary(hData);
    }

    if (!EndUpdateResourceW(hUpd, FALSE)) {
        fwprintf(stderr, L"ERROR: EndUpdateResourceW failed (%lu)\n", GetLastError());
        return 1;
    }

    wprintf(L"Packed standalone single DLL: %ls\n", outDll);
    wprintf(L"  Embedded opt cache : %zu bytes (RCDATA %u)\n", binBytes.size(), kResIdOptBin);
    wprintf(L"  Embedded orig DLL  : %zu bytes (RCDATA %u)\n", origBytes.size(), kResIdOrigDll);
    wprintf(L"  Cloned RT_VERSION  : %d resource(s)\n", vctx.copied);
    return 0;
}
