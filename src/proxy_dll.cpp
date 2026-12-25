// NoExcuse-SR: RDNA 2 & RDNA 3 Proxy DLL (amd_fidelityfx_upscaler_dx12.dll)
// Drop-in wrapper around the official amd_fidelityfx_upscaler_dx12_orig.dll.
// - Forwards all 5 official FFX API exports (ffxConfigure, ffxCreateContext, ffxDestroyContext, ffxDispatch, ffxQuery)
// - Loads user-generated fsr412_rdna3_opt.bin next to this DLL (supports <=1080p Bucket A, 1440p-4K Bucket B, Model B + Model A 3x)
// - Matches stock shaders strictly by exact (FNV-1a64 stockHash, stockSize, isModelA) -> zero false positives
// - Appends AMD Shader Intrinsics UAV (u0, space2147420894) ONLY on RDNA 3 caches that require WMMA (untouched on RDNA 2!)
// - Lock-free hot path + atomic all-or-nothing rollback to stock on any mismatch or error

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <atomic>
#include <fstream>

#include "cache_format.h"
#include "sr_overlay.h"
#include "optiscaler_plugin.h"
#include "apu_compat.h"
#include "ffx_api.h"
#include "ffx_api_types.h"
#include "ffx_api_dx12.h"
#include "ffx_upscale.h"

typedef ffxReturnCode_t (*PFN_ffxConfigure)(ffxContext*, const ffxConfigureDescHeader*);
typedef ffxReturnCode_t (*PFN_ffxCreateContext)(ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
typedef ffxReturnCode_t (*PFN_ffxDestroyContext)(ffxContext*, const ffxAllocationCallbacks*);
typedef ffxReturnCode_t (*PFN_ffxDispatch)(ffxContext*, const ffxDispatchDescHeader*);
typedef ffxReturnCode_t (*PFN_ffxQuery)(ffxContext*, ffxQueryDescHeader*);

typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateComputePSO)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateRootSig)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreatePSO2)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
typedef void    (STDMETHODCALLTYPE *PFN_ClDispatch)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
typedef void    (STDMETHODCALLTYPE *PFN_ClSetPSO)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);

struct ShaderKey {
    uint64_t hash;
    uint32_t size;
    uint32_t modelA;
    uint32_t oddVar;
    bool operator==(const ShaderKey& o) const { return hash == o.hash && size == o.size && modelA == o.modelA && oddVar == o.oddVar; }
};

struct ShaderKeyHash {
    size_t operator()(const ShaderKey& k) const {
        return static_cast<size_t>(k.hash ^ (static_cast<uint64_t>(k.size) * 0x9E3779B97F4A7C15ULL)
            ^ (k.modelA ? 0xA5A5A5A5A5A5A5A5ULL : 0ULL)
            ^ (k.oddVar ? 0x5A5A5A5A5A5A5A5AULL : 0ULL));
    }
};

struct TurboSwapPair {
    ID3D12PipelineState* evenPso   = nullptr;
    ID3D12PipelineState* oddPso    = nullptr; // Mode 1: FSR4- (HW-12P)
    ID3D12PipelineState* litePso   = nullptr; // Mode 2: FSR4- Lite (QTR-12P; may alias oddPso!)
    bool                 oddHalfX  = false;
    bool                 liteHalfX = false;
    bool                 liteHalfY = false;
};

struct TurboPsoTable {
    static constexpr uint32_t MAX_SWAPS = 64;
    static constexpr uint32_t MAX_SKIPS = 64;
    TurboSwapPair        swaps[MAX_SWAPS] = {};
    ID3D12PipelineState* skips[MAX_SKIPS] = {};
    uint32_t             nSwaps = 0;
    uint32_t             nSkips = 0;

    void addSwap(ID3D12PipelineState* ev, ID3D12PipelineState* od, bool oddHalfX = false,
                 ID3D12PipelineState* lt = nullptr, bool liteHalfX = false, bool liteHalfY = false) {
        for (uint32_t i = 0; i < nSwaps; ++i) {
            if (swaps[i].evenPso == ev) {
                if (lt && lt != od && lt != swaps[i].litePso && lt != swaps[i].oddPso) lt->Release();
                if (od && od != swaps[i].oddPso && od != swaps[i].litePso) od->Release();
                return;
            }
        }
        if (nSwaps < MAX_SWAPS) swaps[nSwaps++] = { ev, od, lt, oddHalfX, liteHalfX, liteHalfY };
        else {
            if (lt && lt != od) lt->Release();
            if (od) od->Release();
        }
    }
    void addSkip(ID3D12PipelineState* p) {
        for (uint32_t i = 0; i < nSkips; ++i) if (skips[i] == p) return;
        if (nSkips < MAX_SKIPS) skips[nSkips++] = p;
    }
    void mergeFrom(const TurboPsoTable& src) {
        for (uint32_t i = 0; i < src.nSwaps; ++i) {
            const auto& s = src.swaps[i];
            addSwap(s.evenPso, s.oddPso, s.oddHalfX, s.litePso, s.liteHalfX, s.liteHalfY);
        }
        for (uint32_t i = 0; i < src.nSkips; ++i) addSkip(src.skips[i]);
    }
    void releaseOwned() {
        for (uint32_t i = 0; i < nSwaps; ++i) {
            if (swaps[i].litePso && swaps[i].litePso != swaps[i].oddPso) swaps[i].litePso->Release();
            if (swaps[i].oddPso) swaps[i].oddPso->Release();
            swaps[i].oddPso = nullptr;
            swaps[i].litePso = nullptr;
        }
        nSwaps = 0;
        nSkips = 0;
    }
};

struct ContextInfo {
    uint32_t maxUpW = 0;
    uint32_t maxUpH = 0;
    bool     stockOnly = false;
    bool     isDrs = false;
    bool     isHdr = false;
    uint32_t lastRw = 0;
    uint32_t lastRh = 0;
    uint32_t lastUw = 0;
    uint32_t lastUh = 0;
    uint32_t warmupEvenLeft = 2; // Require 2 warm Even frames after reset/resize so prevP12 is NEVER from a reset frame!
    uint32_t oddParity = 0;
    TurboPsoTable turbo;
};

struct ClVtOverride {
    void**                       vt = nullptr;
    std::atomic<PFN_ClDispatch>  origDispatch{nullptr};
    std::atomic<PFN_ClSetPSO>    origSetPSO{nullptr};
};

struct CachedShader {
    std::vector<uint8_t> bytecode;
    uint32_t flags = 0;
    std::string name;
};

struct DeviceHookEntry {
    PFN_CreateComputePSO origCPO     = nullptr;
    PFN_CreateRootSig    origRootSig = nullptr;
    PFN_CreatePSO2       origPO2     = nullptr;
};

static HMODULE g_hSelf = nullptr;
static HMODULE g_hOrig = nullptr;
static PFN_ffxConfigure      g_origConfigure      = nullptr;
static PFN_ffxCreateContext  g_origCreateContext  = nullptr;
static PFN_ffxDestroyContext g_origDestroyContext = nullptr;
static PFN_ffxDispatch       g_origDispatch       = nullptr;
static PFN_ffxQuery          g_origQuery          = nullptr;

// Monolithic single-DLL mode (deployed as amd_fidelityfx_dx12.dll):
// Routes Upscaler (0x0001xxxx) to FSR 4.1.2 + NoExcuse-SR, and forwards FG/SwapChain/other effects to amd_fidelityfx_dx12.dll.old!
static bool                  g_monolithicMode     = false;
static HMODULE               g_hHostOrig          = nullptr;
static PFN_ffxConfigure      g_hostConfigure      = nullptr;
static PFN_ffxCreateContext  g_hostCreateContext  = nullptr;
static PFN_ffxDestroyContext g_hostDestroyContext = nullptr;
static PFN_ffxDispatch       g_hostDispatch       = nullptr;
static PFN_ffxQuery          g_hostQuery          = nullptr;

static std::mutex g_initMtx;
static bool g_initialized = false;
static bool g_needsAmdExt = false;
static bool g_hasTurboOdd = false;
static bool g_hasLite = false;
static std::atomic<bool>     g_isRdna4Native{false};
static std::atomic<bool>     g_rdna4Checked{false};
static std::atomic<int>      g_srMode{0}; // 0 = FSR4+ (Exact Hybrid), 1 = FSR4- (HW-12P), 2 = FSR4- Lite (QTR-12P)
static std::atomic<int>      g_srSharpness{-1}; // -1 = Auto (game default), 0 = Force Off, 1..100 = Force RCAS (%)
static std::atomic<int>      g_gameSharpness{-1}; // -1 = unknown yet, 0 = game RCAS Off, 1..100 = game RCAS (%)
static std::atomic<uint64_t> g_lastSrDispatchTick{0};
static std::wstring          g_srIniPath;
static std::mutex            g_iniMtx;
static std::unordered_map<ShaderKey, CachedShader, ShaderKeyHash> g_shaderCache;

static std::mutex g_hookMtx;
static std::unordered_map<void**, DeviceHookEntry> g_vtableHooks;
// Lock-free fast path for the primary D3D12 device (99.9999% of game calls bypass g_hookMtx completely!)
static std::atomic<void**>               g_fastVt{nullptr};
static std::atomic<PFN_CreateComputePSO> g_fastOrigCPO{nullptr};
static std::atomic<PFN_CreateRootSig>    g_fastOrigRootSig{nullptr};
static std::atomic<PFN_CreatePSO2>       g_fastOrigPO2{nullptr};

// Lock-free dynamic-vtable-safe CommandList hook state (handles amdxc64 per-CL vtables, Reset reuse & NoExcuse-FG chaining!)
static std::mutex g_clHookMtx;
static constexpr int MAX_CL_VT_OVERRIDES = 32;
static ClVtOverride g_clVtOverrides[MAX_CL_VT_OVERRIDES];
static std::atomic<int> g_clVtOverrideCount{0};
static std::atomic<PFN_ClDispatch> g_primOrigClDispatch{nullptr};
static std::atomic<PFN_ClSetPSO>   g_primOrigClSetPSO{nullptr};
static std::unordered_map<void**, std::pair<PFN_ClDispatch, PFN_ClSetPSO>> g_hookedClVts;
static std::atomic<uint64_t> g_clHookPatchCount{0};

static std::mutex g_ctxMtx;
static std::unordered_map<void*, ContextInfo> g_ctxInfo;
static std::atomic<void*>    g_fastCtx{nullptr};
static std::atomic<uint64_t> g_fastCtxPacked{0}; // [0..23]=maxUpW, [24..47]=maxUpH, [48]=stockOnly, [49]=isDrs

static thread_local int t_inFfxCall = 0;
static thread_local int t_patchedCount = 0;
static thread_local int t_missedCount = 0;
static thread_local int t_fallbackCount = 0;
static thread_local bool t_forceStock = false;
static thread_local uint32_t t_useModelA = 0;
static thread_local int t_activeSrMode = 0;
static thread_local bool t_skipNextDispatch = false;
static thread_local bool t_halfDispatchX = false;
static thread_local bool t_halfDispatchY = false;
static thread_local TurboPsoTable t_activeTurbo = {};
static thread_local TurboPsoTable t_newTurbo = {};

static constexpr WORD kResIdOptBin  = 101;
static constexpr WORD kResIdOrigDll = 102;

static bool g_standaloneMode = false;

static std::wstring getSelfDir() {
    wchar_t buf[MAX_PATH] = {};
    if (g_hSelf && GetModuleFileNameW(g_hSelf, buf, MAX_PATH) > 0) {
        std::wstring s(buf);
        size_t pos = s.find_last_of(L"\\/");
        if (pos != std::wstring::npos) return s.substr(0, pos + 1);
    }
    return L"";
}

static std::wstring getSelfFileNameLower() {
    wchar_t buf[MAX_PATH] = {};
    if (g_hSelf && GetModuleFileNameW(g_hSelf, buf, MAX_PATH) > 0) {
        std::wstring s(buf);
        size_t pos = s.find_last_of(L"\\/");
        std::wstring base = (pos != std::wstring::npos) ? s.substr(pos + 1) : s;
        for (wchar_t& c : base) {
            if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
        }
        return base;
    }
    return L"";
}

static uint64_t getFileSize64(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
}

static std::wstring getLocalCacheDir() {
    wchar_t base[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    std::wstring dir;
    if (n > 0 && n < MAX_PATH) {
        dir = std::wstring(base) + L"\\FSR412_RDNA3_Opt\\";
    } else {
        DWORD tn = GetTempPathW(MAX_PATH, base);
        dir = (tn > 0 && tn < MAX_PATH) ? (std::wstring(base) + L"FSR412_RDNA3_Opt\\") : getSelfDir();
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

static bool getEmbeddedResource(WORD resId, const uint8_t*& outPtr, size_t& outSize) {
    outPtr = nullptr;
    outSize = 0;
    if (!g_hSelf) return false;
    HRSRC hRes = FindResourceW(g_hSelf, MAKEINTRESOURCEW(resId), MAKEINTRESOURCEW(10));
    if (!hRes) return false;
    DWORD sz = SizeofResource(g_hSelf, hRes);
    if (sz == 0) return false;
    HGLOBAL hMem = LoadResource(g_hSelf, hRes);
    if (!hMem) return false;
    const void* p = LockResource(hMem);
    if (!p) return false;
    outPtr = static_cast<const uint8_t*>(p);
    outSize = static_cast<size_t>(sz);
    return true;
}

static std::string wideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

static void logMsg(const char* fmt, ...) {
    static std::mutex logMtx;
    std::lock_guard<std::mutex> lk(logMtx);
    static FILE* fp = nullptr;
    static bool triedOpen = false;
    if (!fp && !triedOpen) {
        triedOpen = true;
        std::wstring selfDir = getSelfDir();
        std::wstring usedPath;
        bool isFallback = false;
        if (!selfDir.empty()) {
            std::wstring primaryPath = selfDir + L"fsr412_rdna3_opt.log";
            fp = _wfopen(primaryPath.c_str(), L"w");
            if (fp) usedPath = primaryPath;
        }
        if (!fp) {
            std::wstring fallbackPath = getLocalCacheDir() + L"fsr412_rdna3_opt.log";
            fp = _wfopen(fallbackPath.c_str(), L"w");
            if (fp) { usedPath = fallbackPath; isFallback = true; }
        }
        if (fp) {
            SYSTEMTIME st{};
            GetLocalTime(&st);
            DWORD pid = GetCurrentProcessId();
            wchar_t exeBuf[MAX_PATH] = {};
            DWORD exeLen = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
            std::wstring exePath = (exeLen > 0 && exeLen < MAX_PATH) ? std::wstring(exeBuf, exeLen) : L"<unknown>";
            std::string exeUtf8 = wideToUtf8(exePath);
            std::string logUtf8 = wideToUtf8(usedPath);
            fprintf(fp,
                "[FSR4-OPT] Session start: %04u-%02u-%02u %02u:%02u:%02u.%03u | PID=%lu | EXE=%s | Log=%s%s\n",
                static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth), static_cast<unsigned>(st.wDay),
                static_cast<unsigned>(st.wHour), static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond),
                static_cast<unsigned>(st.wMilliseconds),
                static_cast<unsigned long>(pid), exeUtf8.c_str(), logUtf8.c_str(),
                isFallback ? " (fallback)" : "");
            fflush(fp);
        }
    }
    if (!fp) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    va_end(ap);
    fflush(fp);
}

static bool bufContainsAscii(const uint8_t* data, size_t len, const char* needle) {
    if (!data || !needle) return false;
    size_t nlen = strlen(needle);
    if (nlen == 0 || len < nlen) return false;
    const uint8_t first = static_cast<uint8_t>(needle[0]);
    const size_t limit = len - nlen;
    for (size_t i = 0; i <= limit; ++i) {
        if (data[i] == first && memcmp(data + i, needle, nlen) == 0) return true;
    }
    return false;
}

static bool hasWrapperMarker(const uint8_t* data, size_t len) {
    static const char* kMarkers[] = {
        "[FSR4-OPT]",
        "fsr412_rdna3_opt.bin",
        "FSR412_RDNA3_Opt",
        "NoExcuse-SR",
        "NoExcuseSR_",
        "OptiPluginInit"
    };
    for (const char* m : kMarkers) {
        if (bufContainsAscii(data, len, m)) return true;
    }
    return false;
}

// Inspect a candidate DLL on disk BEFORE LoadLibraryW (never executes DllMain of wrappers or non-PE debris!)
static bool inspectCoreDllCandidate(const std::wstring& path, bool requireFfxCore, const char*& rejectReason) {
    rejectReason = nullptr;
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        rejectReason = "cannot open file";
        return false;
    }
    struct HandleGuard { HANDLE h; ~HandleGuard() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); } } hg{ hf };

    LARGE_INTEGER liSize{};
    if (!GetFileSizeEx(hf, &liSize) || liSize.QuadPart < static_cast<LONGLONG>(sizeof(IMAGE_DOS_HEADER) + sizeof(IMAGE_NT_HEADERS64))) {
        rejectReason = "file too small for PE64";
        return false;
    }
    const uint64_t fileSize = static_cast<uint64_t>(liSize.QuadPart);

    auto readAt = [&](uint64_t off, void* dst, size_t sz) -> bool {
        if (off >= fileSize || sz > fileSize - off) return false;
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(off);
        if (!SetFilePointerEx(hf, li, nullptr, FILE_BEGIN)) return false;
        uint8_t* p = static_cast<uint8_t*>(dst);
        size_t rem = sz;
        while (rem > 0) {
            DWORD chunk = static_cast<DWORD>(rem > (4u * 1024u * 1024u) ? (4u * 1024u * 1024u) : rem);
            DWORD rd = 0;
            if (!ReadFile(hf, p, chunk, &rd, nullptr) || rd == 0) return false;
            p += rd;
            rem -= rd;
        }
        return true;
    };

    IMAGE_DOS_HEADER dos{};
    if (!readAt(0, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0) {
        rejectReason = "invalid DOS/MZ signature";
        return false;
    }
    const uint64_t ntOff = static_cast<uint64_t>(dos.e_lfanew);
    IMAGE_NT_HEADERS64 nt{};
    if (!readAt(ntOff, &nt, sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        (nt.FileHeader.Characteristics & IMAGE_FILE_DLL) == 0 ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        rejectReason = "not a valid 64-bit PE DLL";
        return false;
    }

    const uint16_t numSec = nt.FileHeader.NumberOfSections;
    if (numSec == 0 || numSec > 96) {
        rejectReason = "invalid PE section count";
        return false;
    }
    const uint64_t secOff = ntOff + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    std::vector<IMAGE_SECTION_HEADER> secs(numSec);
    if (!readAt(secOff, secs.data(), static_cast<size_t>(numSec) * sizeof(IMAGE_SECTION_HEADER))) {
        rejectReason = "truncated PE section table";
        return false;
    }

    auto rvaToFileOff = [&](uint32_t rva, uint64_t& outOff) -> bool {
        for (const auto& s : secs) {
            uint32_t va = s.VirtualAddress;
            uint32_t span = (s.Misc.VirtualSize > s.SizeOfRawData) ? s.Misc.VirtualSize : s.SizeOfRawData;
            if (rva >= va && rva < va + span) {
                uint32_t delta = rva - va;
                if (delta >= s.SizeOfRawData) return false;
                outOff = static_cast<uint64_t>(s.PointerToRawData) + delta;
                return outOff < fileSize;
            }
        }
        return false;
    };

    // 1. Reject packed resource wrappers (official AMD FSR DLL keeps shaders in .rdata; .rsrc is ~1 KB)
    if (requireFfxCore) {
        for (const auto& s : secs) {
            if (memcmp(s.Name, ".rsrc", 5) == 0 && s.SizeOfRawData > 10u * 1024u * 1024u) {
                rejectReason = "oversized .rsrc section (packed NoExcuse-SR wrapper)";
                return false;
            }
        }
    }

    // 2. Inspect PE Export Directory for wrapper exports & required FFX API exports
    const auto& expDirEntry = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    bool hasFfxCreate = false;
    bool hasFfxDispatch = false;
    if (expDirEntry.VirtualAddress != 0 && expDirEntry.Size >= sizeof(IMAGE_EXPORT_DIRECTORY)) {
        uint64_t expOff = 0;
        IMAGE_EXPORT_DIRECTORY expDir{};
        if (rvaToFileOff(expDirEntry.VirtualAddress, expOff) && readAt(expOff, &expDir, sizeof(expDir))) {
            const uint32_t nNames = (expDir.NumberOfNames < 4096u) ? expDir.NumberOfNames : 4096u;
            uint64_t namesOff = 0;
            if (nNames > 0 && rvaToFileOff(expDir.AddressOfNames, namesOff)) {
                std::vector<uint32_t> nameRvas(nNames);
                if (readAt(namesOff, nameRvas.data(), static_cast<size_t>(nNames) * sizeof(uint32_t))) {
                    char nameBuf[128];
                    for (uint32_t i = 0; i < nNames; ++i) {
                        uint64_t nOff = 0;
                        if (!rvaToFileOff(nameRvas[i], nOff)) continue;
                        size_t toRead = static_cast<size_t>((fileSize - nOff < sizeof(nameBuf) - 1) ? (fileSize - nOff) : (sizeof(nameBuf) - 1));
                        if (toRead == 0 || !readAt(nOff, nameBuf, toRead)) continue;
                        nameBuf[toRead] = '\0';
                        if (strncmp(nameBuf, "NoExcuseSR_", 11) == 0 ||
                            strncmp(nameBuf, "NoExcuseFG_", 11) == 0 ||
                            strcmp(nameBuf, "OptiPluginInit") == 0) {
                            rejectReason = "contains NoExcuse wrapper export";
                            return false;
                        }
                        if (strcmp(nameBuf, "ffxCreateContext") == 0) hasFfxCreate = true;
                        else if (strcmp(nameBuf, "ffxDispatch") == 0) hasFfxDispatch = true;
                    }
                }
            }
        }
    }
    if (!hasFfxCreate || !hasFfxDispatch) {
        rejectReason = "missing FFX API exports (ffxCreateContext/ffxDispatch)";
        return false;
    }

    // 3. Scan head (up to 1 MiB) and .rdata (up to 1 MiB) for embedded NoExcuse-SR wrapper strings
    const size_t headLen = static_cast<size_t>((fileSize < 1024ULL * 1024ULL) ? fileSize : (1024ULL * 1024ULL));
    std::vector<uint8_t> scanBuf(headLen);
    if (readAt(0, scanBuf.data(), headLen) && hasWrapperMarker(scanBuf.data(), scanBuf.size())) {
        rejectReason = "contains NoExcuse-SR wrapper marker in PE image";
        return false;
    }
    for (const auto& s : secs) {
        if (memcmp(s.Name, ".rdata", 6) == 0 && s.SizeOfRawData > 0 && s.PointerToRawData >= headLen) {
            size_t rLen = static_cast<size_t>((s.SizeOfRawData < 1024u * 1024u) ? s.SizeOfRawData : (1024u * 1024u));
            if (static_cast<uint64_t>(s.PointerToRawData) + rLen <= fileSize) {
                scanBuf.resize(rLen);
                if (readAt(s.PointerToRawData, scanBuf.data(), rLen) && hasWrapperMarker(scanBuf.data(), scanBuf.size())) {
                    rejectReason = "contains NoExcuse-SR wrapper marker in .rdata";
                    return false;
                }
            }
            break;
        }
    }
    return true;
}

static HMODULE tryLoadValidatedCoreDll(const std::wstring& path, bool requireFfxCore, const char* contextTag) {
    const char* rejectReason = nullptr;
    if (!inspectCoreDllCandidate(path, requireFfxCore, rejectReason)) {
        std::string pUtf8 = wideToUtf8(path);
        logMsg("[FSR4-OPT] WARNING: Skipping %s '%s' (%s) to prevent double-wrapping.\n",
            contextTag, pUtf8.c_str(), rejectReason ? rejectReason : "invalid");
        return nullptr;
    }
    HMODULE hm = LoadLibraryW(path.c_str());
    if (!hm) return nullptr;
    if (hm == g_hSelf ||
        GetProcAddress(hm, "NoExcuseSR_HasTurbo") != nullptr ||
        GetProcAddress(hm, "NoExcuseSR_GetMode") != nullptr ||
        GetProcAddress(hm, "OptiPluginInit") != nullptr) {
        std::string pUtf8 = wideToUtf8(path);
        logMsg("[FSR4-OPT] WARNING: Loaded %s '%s' unexpectedly exports NoExcuse wrapper symbols; unloading.\n",
            contextTag, pUtf8.c_str());
        if (hm != g_hSelf) FreeLibrary(hm);
        return nullptr;
    }
    return hm;
}

static bool parseCacheMemory(const uint8_t* data, size_t len, const char* sourceLabel) {
    if (!data || len < sizeof(fsr4opt::CacheFileHeader)) {
        logMsg("[FSR4-OPT] Invalid cache size from %s; running stock passthrough.\n", sourceLabel);
        return false;
    }
    fsr4opt::CacheFileHeader fh{};
    memcpy(&fh, data, sizeof(fh));
    if (fh.magic != fsr4opt::CACHE_MAGIC ||
        fh.version != fsr4opt::CACHE_VERSION ||
        fh.entryCount == 0 || fh.entryCount > 1024) {
        logMsg("[FSR4-OPT] Invalid cache header from %s; running stock passthrough.\n", sourceLabel);
        return false;
    }
    size_t tableEnd = sizeof(fsr4opt::CacheFileHeader) + static_cast<size_t>(fh.entryCount) * sizeof(fsr4opt::CacheEntryHeader);
    if (tableEnd > len) {
        logMsg("[FSR4-OPT] Truncated cache table from %s; running stock passthrough.\n", sourceLabel);
        return false;
    }

    const auto* entries = reinterpret_cast<const fsr4opt::CacheEntryHeader*>(data + sizeof(fsr4opt::CacheFileHeader));
    size_t loaded = 0;
    g_needsAmdExt = false;
    g_hasTurboOdd = false;
    g_hasLite = false;
    for (uint32_t i = 0; i < fh.entryCount; ++i) {
        const auto& e = entries[i];
        if (e.optSize == 0 || e.optSize > 16u * 1024u * 1024u) continue;
        if (static_cast<size_t>(e.optOffset) + static_cast<size_t>(e.optSize) > len) continue;
        if (e.flags & fsr4opt::FLAG_NEEDS_AMD_EXT_UAV) g_needsAmdExt = true;
        uint32_t variant = 0u;
        if (e.flags & fsr4opt::FLAG_LITE_VARIANT) { variant = 2u; g_hasLite = true; g_hasTurboOdd = true; }
        else if (e.flags & fsr4opt::FLAG_TURBO_ODD_VARIANT) { variant = 1u; g_hasTurboOdd = true; }
        CachedShader cs;
        cs.bytecode.assign(data + e.optOffset, data + e.optOffset + e.optSize);
        cs.flags = e.flags;
        cs.name.assign(e.name, strnlen(e.name, sizeof(e.name)));
        uint32_t isModelA = (e.flags & fsr4opt::FLAG_MODEL_A) ? 1u : 0u;
        g_shaderCache[{ e.stockHash, e.stockSize, isModelA, variant }] = std::move(cs);
        ++loaded;
    }
    logMsg("[FSR4-OPT] Loaded %zu optimized shaders from %s (backend=%s, modes=%s).\n",
        loaded, sourceLabel, g_needsAmdExt ? "RDNA3(WMMA+DP4A)" : "Unified-DP4A+FP16(RDNA2/3)",
        g_hasLite ? "FSR4+/FSR4-(HW12P)/FSR4-Lite(QTR12P)" : (g_hasTurboOdd ? "FSR4+/FSR4-(HW12P)" : "FSR4+"));
    return loaded > 0;
}

static bool tryLoadCacheFile(const std::wstring& path, const char* label) {
    FILE* fp = _wfopen(path.c_str(), L"rb");
    if (!fp) return false;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz > 0) {
        std::vector<uint8_t> buf(static_cast<size_t>(sz));
        if (fread(buf.data(), 1, buf.size(), fp) == buf.size()) {
            fclose(fp);
            return parseCacheMemory(buf.data(), buf.size(), label);
        }
    }
    fclose(fp);
    return false;
}

static void loadCacheLocked(const std::wstring& dir) {
    // 1. Prefer external fsr412_rdna3_opt.bin next to DLL if present (allows per-game override)
    if (tryLoadCacheFile(dir + L"fsr412_rdna3_opt.bin", "local fsr412_rdna3_opt.bin")) return;

    // 2. Global shared shader cache in %LOCALAPPDATA%\FSR412_RDNA3_Opt\ (zero per-game duplication!)
    std::wstring cacheDir = getLocalCacheDir();
    if (tryLoadCacheFile(cacheDir + L"fsr412_rdna3_opt.bin", "%LOCALAPPDATA%\\FSR412_RDNA3_Opt\\fsr412_rdna3_opt.bin")) return;
    if (tryLoadCacheFile(cacheDir + L"fsr412_opt_v210_unified.bin", "%LOCALAPPDATA%\\FSR412_RDNA3_Opt\\fsr412_opt_v210_unified.bin")) return;
    if (tryLoadCacheFile(cacheDir + L"fsr412_opt_v210_unified_rdna2.bin", "%LOCALAPPDATA%\\FSR412_RDNA3_Opt\\fsr412_opt_v210_unified_rdna2.bin")) return;

    // 3. Fallback to embedded RCDATA(101) inside single-file standalone DLL
    const uint8_t* resPtr = nullptr;
    size_t resSize = 0;
    if (getEmbeddedResource(kResIdOptBin, resPtr, resSize)) {
        parseCacheMemory(resPtr, resSize, "embedded RCDATA");
        return;
    }

    logMsg("[FSR4-OPT] No shader cache found (local, global, or embedded); running stock passthrough.\n");
}

static HMODULE loadEmbeddedOrigDll() {
    const uint8_t* resPtr = nullptr;
    size_t resSize = 0;
    if (!getEmbeddedResource(kResIdOrigDll, resPtr, resSize)) return nullptr;

    uint64_t h = fsr4opt::fnv1a64(resPtr, resSize);
    wchar_t nameBuf[128] = {};
    swprintf(nameBuf, 128, L"fsr412_orig_%016llX.dll", static_cast<unsigned long long>(h));

    std::wstring cacheDir = getLocalCacheDir();
    std::wstring targetPath = cacheDir + nameBuf;

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    bool needWrite = true;
    if (GetFileAttributesExW(targetPath.c_str(), GetFileExInfoStandard, &fad)) {
        uint64_t fsz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        if (fsz == resSize) needWrite = false;
    }

    if (needWrite) {
        wchar_t tmpBuf[64] = {};
        swprintf(tmpBuf, 64, L".%lu.tmp", GetCurrentProcessId());
        std::wstring tmpPath = targetPath + tmpBuf;
        HANDLE hf = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            size_t writtenTot = 0;
            bool ok = true;
            while (writtenTot < resSize) {
                DWORD chunk = static_cast<DWORD>((resSize - writtenTot > 4u * 1024u * 1024u) ? (4u * 1024u * 1024u) : (resSize - writtenTot));
                DWORD wr = 0;
                if (!WriteFile(hf, resPtr + writtenTot, chunk, &wr, nullptr) || wr == 0) { ok = false; break; }
                writtenTot += wr;
            }
            CloseHandle(hf);
            if (ok) {
                if (!MoveFileExW(tmpPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    // Another process may already hold/have moved the exact same hash file
                    DeleteFileW(tmpPath.c_str());
                }
            } else {
                DeleteFileW(tmpPath.c_str());
            }
        }
    }

    return LoadLibraryW(targetPath.c_str());
}

static HMODULE loadGlobalFsr412Core(std::wstring& outPath) {
    std::wstring cacheDir = getLocalCacheDir();
    std::wstring corePath = cacheDir + L"fsr412_core.dll";
    if (getFileSize64(corePath) >= 40ULL * 1024ULL * 1024ULL) {
        HMODULE hm = tryLoadValidatedCoreDll(corePath, true, "global core");
        if (hm) { outPath = corePath; return hm; }
    }
    WIN32_FIND_DATAW fd{};
    std::wstring pat = cacheDir + L"fsr412_orig_*.dll";
    HANDLE hFind = FindFirstFileW(pat.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                uint64_t fsz = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                if (fsz >= 40ULL * 1024ULL * 1024ULL) {
                    std::wstring cand = cacheDir + fd.cFileName;
                    HMODULE hm = tryLoadValidatedCoreDll(cand, true, "legacy global core");
                    if (hm) { FindClose(hFind); outPath = cand; return hm; }
                }
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    return nullptr;
}

static bool ensureInit() {
    std::lock_guard<std::mutex> lk(g_initMtx);
    if (g_initialized) return g_hOrig != nullptr || g_hHostOrig != nullptr;
    g_initialized = true;

    std::wstring dir = getSelfDir();
    std::wstring selfName = getSelfFileNameLower();
    g_monolithicMode = (selfName == L"amd_fidelityfx_dx12.dll");

    // In Monolithic mode (amd_fidelityfx_dx12.dll), bind the game's original DLL for non-Upscaler effects (FG/SwapChain/Denoiser)
    if (g_monolithicMode) {
        const wchar_t* hostCands[2] = { L"amd_fidelityfx_dx12.dll.old", L"amd_fidelityfx_dx12_orig.dll" };
        for (const wchar_t* hc : hostCands) {
            std::wstring hp = dir + hc;
            if (getFileSize64(hp) > 0) {
                HMODULE hm = tryLoadValidatedCoreDll(hp, false, "monolithic host");
                if (hm && hm != g_hSelf) {
                    g_hHostOrig          = hm;
                    g_hostConfigure      = reinterpret_cast<PFN_ffxConfigure>(GetProcAddress(hm, "ffxConfigure"));
                    g_hostCreateContext  = reinterpret_cast<PFN_ffxCreateContext>(GetProcAddress(hm, "ffxCreateContext"));
                    g_hostDestroyContext = reinterpret_cast<PFN_ffxDestroyContext>(GetProcAddress(hm, "ffxDestroyContext"));
                    g_hostDispatch       = reinterpret_cast<PFN_ffxDispatch>(GetProcAddress(hm, "ffxDispatch"));
                    g_hostQuery          = reinterpret_cast<PFN_ffxQuery>(GetProcAddress(hm, "ffxQuery"));
                    logMsg("[FSR4-OPT] Monolithic host DLL loaded: %s -> %p (non-Upscaler effects preserved)\n",
                        wideToUtf8(hc).c_str(), hm);
                    break;
                }
            }
        }
        if (!g_hHostOrig) {
            logMsg("[FSR4-OPT] WARNING: Monolithic mode active but amd_fidelityfx_dx12.dll.old not found in game dir!\n");
        }
    }

    // Locate Official AMD FSR 4.1.2.4555 Core DLL (~55 MB):
    //   1) Local *_orig.dll / .dll.old ONLY if >= 40 MB AND validated non-wrapper (prevents double-wrapping!)
    //   2) Global shared %LOCALAPPDATA%\FSR412_RDNA3_Opt\fsr412_core.dll (zero per-game duplication!)
    //   3) Embedded RCDATA(102) for personal standalone single-DLL builds
    //   4) Any validated local *_orig.dll / .dll.old fallback (>= 15 MB) so older DLLs never fail to boot
    std::wstring coreSource;
    if (!g_monolithicMode) {
        const wchar_t* localCands[2] = { L"amd_fidelityfx_upscaler_dx12_orig.dll", L"amd_fidelityfx_upscaler_dx12.dll.old" };
        for (const wchar_t* lc : localCands) {
            std::wstring lp = dir + lc;
            if (getFileSize64(lp) >= 40ULL * 1024ULL * 1024ULL) {
                g_hOrig = tryLoadValidatedCoreDll(lp, true, "local backup core");
                if (g_hOrig) { g_standaloneMode = false; coreSource = lp; break; }
            }
        }
    }
    if (!g_hOrig) {
        g_hOrig = loadGlobalFsr412Core(coreSource);
        if (g_hOrig) g_standaloneMode = true;
    }
    if (!g_hOrig) {
        g_hOrig = loadEmbeddedOrigDll();
        if (g_hOrig) { g_standaloneMode = true; coreSource = L"embedded RCDATA(102)"; }
    }
    if (!g_hOrig && !g_monolithicMode) {
        const wchar_t* localCands[2] = { L"amd_fidelityfx_upscaler_dx12_orig.dll", L"amd_fidelityfx_upscaler_dx12.dll.old" };
        for (const wchar_t* lc : localCands) {
            std::wstring lp = dir + lc;
            if (getFileSize64(lp) >= 15ULL * 1024ULL * 1024ULL) {
                g_hOrig = tryLoadValidatedCoreDll(lp, false, "local fallback core");
                if (g_hOrig) { g_standaloneMode = false; coreSource = lp; break; }
            }
        }
    }
    if (!g_hOrig && g_monolithicMode && g_hHostOrig) {
        g_hOrig = g_hHostOrig;
        coreSource = L"monolithic host fallback";
    }

    if (!g_hOrig) {
        logMsg("[FSR4-OPT] ERROR: Could not load official FSR 4.1.2 core DLL (monolithic=%d, err=%lu)\n",
            (int)g_monolithicMode, GetLastError());
        return false;
    }

    noexcuse_apu::installCoreApuCompat(g_hOrig, [](uint16_t devId, uint32_t origFam, uint32_t origRev) {
        logMsg("[FSR4-OPT] [APU-COMPAT] Remapped AMD APU (DeviceId=0x%04X, family=0x%X, rev=0x%X) -> Navi 2x (0x8F/0x28) for full 14-pass FSR 4.1.2 INT8\n",
            (unsigned)devId, (unsigned)origFam, (unsigned)origRev);
    });

    g_origConfigure      = reinterpret_cast<PFN_ffxConfigure>(GetProcAddress(g_hOrig, "ffxConfigure"));
    g_origCreateContext  = reinterpret_cast<PFN_ffxCreateContext>(GetProcAddress(g_hOrig, "ffxCreateContext"));
    g_origDestroyContext = reinterpret_cast<PFN_ffxDestroyContext>(GetProcAddress(g_hOrig, "ffxDestroyContext"));
    g_origDispatch       = reinterpret_cast<PFN_ffxDispatch>(GetProcAddress(g_hOrig, "ffxDispatch"));
    g_origQuery          = reinterpret_cast<PFN_ffxQuery>(GetProcAddress(g_hOrig, "ffxQuery"));

    loadCacheLocked(dir);

    // Load persistent SR mode & optional RCAS sharpness override from noexcuse_sr.ini next to this DLL
    g_srIniPath = dir + L"noexcuse_sr.ini";
    if (g_hasTurboOdd) {
        wchar_t val[32] = {};
        GetPrivateProfileStringW(L"NoExcuseSR", L"Mode", L"FSR4+", val, 32, g_srIniPath.c_str());
        int parsedMode = 0;
        if (g_hasLite && (_wcsicmp(val, L"FSR4- Lite") == 0 || _wcsicmp(val, L"FSR4-Lite") == 0 ||
                          _wcsicmp(val, L"FSR4Lite") == 0 || _wcsicmp(val, L"Lite") == 0 || _wcsicmp(val, L"2") == 0)) {
            parsedMode = 2;
        } else if (_wcsicmp(val, L"FSR4-") == 0 || _wcsicmp(val, L"Turbo") == 0 || _wcsicmp(val, L"1") == 0) {
            parsedMode = 1;
        }
        g_srMode.store(parsedMode, std::memory_order_release);
    } else {
        g_srMode.store(0, std::memory_order_release);
    }
    {
        wchar_t sval[32] = {};
        GetPrivateProfileStringW(L"NoExcuseSR", L"Sharpness", L"Auto", sval, 32, g_srIniPath.c_str());
        int parsed = -1;
        if (sval[0] == L'\0' || _wcsicmp(sval, L"Auto") == 0 || _wcsicmp(sval, L"-1") == 0) {
            parsed = -1;
        } else if (_wcsicmp(sval, L"Off") == 0 || _wcsicmp(sval, L"Disabled") == 0) {
            parsed = 0;
        } else {
            bool hasDot = (wcschr(sval, L'.') != nullptr || wcschr(sval, L',') != nullptr);
            if (hasDot) {
                for (wchar_t* p = sval; *p; ++p) if (*p == L',') *p = L'.';
                double fv = wcstod(sval, nullptr);
                if (fv < 0.0) parsed = -1;
                else if (fv == 0.0) parsed = 0;
                else if (fv <= 1.0) parsed = (int)std::clamp((int)lround(fv * 100.0), 1, 100);
                else parsed = (int)std::clamp((int)lround(fv), 1, 100);
            } else {
                long iv = wcstol(sval, nullptr, 10);
                if (iv < 0) parsed = -1;
                else if (iv == 0) parsed = 0;
                else parsed = (int)std::clamp((int)iv, 1, 100);
            }
        }
        g_srSharpness.store(parsed, std::memory_order_release);
    }
    {
        int sh = g_srSharpness.load(std::memory_order_relaxed);
        char shBuf[24];
        if (sh < 0) snprintf(shBuf, sizeof(shBuf), "Auto");
        else if (sh == 0) snprintf(shBuf, sizeof(shBuf), "Off");
        else snprintf(shBuf, sizeof(shBuf), "%d%%", sh);
        int actMode = g_srMode.load(std::memory_order_relaxed);
        const char* actName = (actMode == 2 && g_hasLite) ? "FSR4- Lite (QTR-12P)" : (actMode >= 1 ? "FSR4- (HW-12P)" : "FSR4+ (Exact Hybrid)");
        logMsg("[FSR4-OPT] NoExcuse-SR v2.2.5 initialized (layout=%s, core=%s, activeMode=%s, RCAS=%s).\n",
            g_monolithicMode ? "MONOLITHIC(amd_fidelityfx_dx12.dll)" : "MODULAR(upscaler)",
            wideToUtf8(coreSource).c_str(), actName, shBuf);
    }
    return true;
}

// Serialized, coalescing background INI writer: reads CURRENT atomic g_srMode & g_srSharpness
// inside g_iniMtx so rapid toggles can NEVER reorder writes or persist stale state!
static std::atomic<bool> g_iniSavePending{false};
static std::atomic<bool> g_iniWorkerActive{false};
static std::atomic<bool> g_iniDirtyMode{false};
static std::atomic<bool> g_iniDirtySharp{false};

static void flushSrIniSnapshotLocked() {
    std::lock_guard<std::mutex> lk(g_iniMtx);
    if (g_srIniPath.empty()) return;
    if (g_iniDirtyMode.exchange(false, std::memory_order_acq_rel)) {
        const int m = g_hasTurboOdd ? g_srMode.load(std::memory_order_acquire) : 0;
        const wchar_t* s = (m == 2 && g_hasLite) ? L"FSR4- Lite" : (m >= 1 ? L"FSR4-" : L"FSR4+");
        WritePrivateProfileStringW(L"NoExcuseSR", L"Mode", s, g_srIniPath.c_str());
    }
    if (g_iniDirtySharp.exchange(false, std::memory_order_acq_rel)) {
        const int v = g_srSharpness.load(std::memory_order_acquire);
        wchar_t buf[24];
        if (v < 0) {
            wcscpy(buf, L"Auto");
        } else {
            const int c = std::clamp(v, 0, 100);
            swprintf(buf, 24, L"%d.%02d", c / 100, c % 100);
        }
        WritePrivateProfileStringW(L"NoExcuseSR", L"Sharpness", buf, g_srIniPath.c_str());
    }
}

static DWORD WINAPI srIniSaveWorker(LPVOID) {
    for (;;) {
        g_iniSavePending.store(false, std::memory_order_seq_cst);
        flushSrIniSnapshotLocked();
        if (!g_iniSavePending.load(std::memory_order_seq_cst)) {
            g_iniWorkerActive.store(false, std::memory_order_seq_cst);
            // Post-release double-check eliminates any lost-wakeup race with scheduleSrIniSave()
            if (g_iniSavePending.load(std::memory_order_seq_cst) &&
                !g_iniWorkerActive.exchange(true, std::memory_order_seq_cst)) {
                continue;
            }
            break;
        }
    }
    return 0;
}

static void scheduleSrIniSave(bool dirtyMode, bool dirtySharp) {
    if (dirtyMode)  g_iniDirtyMode.store(true, std::memory_order_release);
    if (dirtySharp) g_iniDirtySharp.store(true, std::memory_order_release);
    g_iniSavePending.store(true, std::memory_order_seq_cst);
    if (!g_iniWorkerActive.exchange(true, std::memory_order_seq_cst)) {
        HANDLE ht = CreateThread(nullptr, 0, &srIniSaveWorker, nullptr, 0, nullptr);
        if (ht) {
            CloseHandle(ht);
        } else {
            srIniSaveWorker(nullptr);
        }
    }
}

static void saveSrSharpnessIni(int) {
    scheduleSrIniSave(false, true);
}

static void saveSrModeIni(int) {
    scheduleSrIniSave(true, false);
}

static inline PFN_CreateComputePSO getOrigCPO(void* devObj) {
    void** vt = *reinterpret_cast<void***>(devObj);
    if (vt == g_fastVt.load(std::memory_order_acquire)) {
        return g_fastOrigCPO.load(std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> lk(g_hookMtx);
    auto it = g_vtableHooks.find(vt);
    return (it != g_vtableHooks.end()) ? it->second.origCPO : nullptr;
}

static inline PFN_CreateRootSig getOrigRootSig(void* devObj) {
    void** vt = *reinterpret_cast<void***>(devObj);
    if (vt == g_fastVt.load(std::memory_order_acquire)) {
        return g_fastOrigRootSig.load(std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> lk(g_hookMtx);
    auto it = g_vtableHooks.find(vt);
    return (it != g_vtableHooks.end()) ? it->second.origRootSig : nullptr;
}

static inline PFN_CreatePSO2 getOrigPO2(void* devObj) {
    void** vt = *reinterpret_cast<void***>(devObj);
    if (vt == g_fastVt.load(std::memory_order_acquire)) {
        return g_fastOrigPO2.load(std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> lk(g_hookMtx);
    auto it = g_vtableHooks.find(vt);
    return (it != g_vtableHooks.end()) ? it->second.origPO2 : nullptr;
}

static inline uint64_t packCtxInfo(const ContextInfo& ci) {
    return (static_cast<uint64_t>(ci.maxUpW & 0xFFFFFFu)) |
           (static_cast<uint64_t>(ci.maxUpH & 0xFFFFFFu) << 24) |
           (ci.stockOnly ? (1ULL << 48) : 0ULL) |
           (ci.isDrs     ? (1ULL << 49) : 0ULL) |
           (ci.isHdr     ? (1ULL << 50) : 0ULL);
}

static inline ContextInfo unpackCtxInfo(uint64_t p) {
    ContextInfo ci{};
    ci.maxUpW    = static_cast<uint32_t>(p & 0xFFFFFFu);
    ci.maxUpH    = static_cast<uint32_t>((p >> 24) & 0xFFFFFFu);
    ci.stockOnly = ((p >> 48) & 1ULL) != 0;
    ci.isDrs     = ((p >> 49) & 1ULL) != 0;
    ci.isHdr     = ((p >> 50) & 1ULL) != 0;
    return ci;
}

static HRESULT STDMETHODCALLTYPE hkCreateRootSig(
    ID3D12Device* d, UINT nodeMask, const void* blob, SIZE_T blobLen, REFIID riid, void** pp) {
    auto orig = getOrigRootSig(d);
    if (!orig) return E_FAIL;
    if (!g_needsAmdExt || t_inFfxCall == 0) return orig(d, nodeMask, blob, blobLen, riid, pp);

    if (t_inFfxCall > 0 && !t_forceStock && !g_shaderCache.empty() && blob && blobLen > 0) {
        ID3D12VersionedRootSignatureDeserializer* deser = nullptr;
        if (SUCCEEDED(D3D12CreateVersionedRootSignatureDeserializer(blob, blobLen, IID_PPV_ARGS(&deser))) && deser) {
            const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vdesc = deser->GetUnconvertedRootSignatureDesc();
            if (vdesc && vdesc->Version == D3D_ROOT_SIGNATURE_VERSION_1_1) {
                const auto& d11 = vdesc->Desc_1_1;
                bool hasExt = false;
                for (UINT i = 0; i < d11.NumParameters; ++i) {
                    if (d11.pParameters[i].ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV &&
                        d11.pParameters[i].Descriptor.RegisterSpace == 2147420894u) {
                        hasExt = true;
                        break;
                    }
                }
                if (!hasExt) {
                    std::vector<D3D12_ROOT_PARAMETER1> params(d11.pParameters, d11.pParameters + d11.NumParameters);
                    D3D12_ROOT_PARAMETER1 ext{};
                    ext.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
                    ext.Descriptor.ShaderRegister = 0;
                    ext.Descriptor.RegisterSpace  = 2147420894u;
                    ext.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
                    ext.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                    params.push_back(ext);

                    D3D12_VERSIONED_ROOT_SIGNATURE_DESC nv = *vdesc;
                    nv.Desc_1_1.NumParameters = static_cast<UINT>(params.size());
                    nv.Desc_1_1.pParameters   = params.data();

                    ID3DBlob *sb = nullptr, *eb = nullptr;
                    if (SUCCEEDED(D3D12SerializeVersionedRootSignature(&nv, &sb, &eb)) && sb) {
                        HRESULT hr = orig(d, nodeMask, sb->GetBufferPointer(), sb->GetBufferSize(), riid, pp);
                        sb->Release();
                        if (eb) eb->Release();
                        deser->Release();
                        if (SUCCEEDED(hr)) return hr;
                        return orig(d, nodeMask, blob, blobLen, riid, pp);
                    }
                    if (eb) eb->Release();
                }
            } else if (vdesc && vdesc->Version == D3D_ROOT_SIGNATURE_VERSION_1_0) {
                const auto& d10 = vdesc->Desc_1_0;
                bool hasExt = false;
                for (UINT i = 0; i < d10.NumParameters; ++i) {
                    if (d10.pParameters[i].ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV &&
                        d10.pParameters[i].Descriptor.RegisterSpace == 2147420894u) {
                        hasExt = true;
                        break;
                    }
                }
                if (!hasExt) {
                    std::vector<D3D12_ROOT_PARAMETER> params(d10.pParameters, d10.pParameters + d10.NumParameters);
                    D3D12_ROOT_PARAMETER ext{};
                    ext.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
                    ext.Descriptor.ShaderRegister = 0;
                    ext.Descriptor.RegisterSpace  = 2147420894u;
                    ext.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                    params.push_back(ext);

                    D3D12_VERSIONED_ROOT_SIGNATURE_DESC nv = *vdesc;
                    nv.Desc_1_0.NumParameters = static_cast<UINT>(params.size());
                    nv.Desc_1_0.pParameters   = params.data();

                    ID3DBlob *sb = nullptr, *eb = nullptr;
                    if (SUCCEEDED(D3D12SerializeVersionedRootSignature(&nv, &sb, &eb)) && sb) {
                        HRESULT hr = orig(d, nodeMask, sb->GetBufferPointer(), sb->GetBufferSize(), riid, pp);
                        sb->Release();
                        if (eb) eb->Release();
                        deser->Release();
                        if (SUCCEEDED(hr)) return hr;
                        return orig(d, nodeMask, blob, blobLen, riid, pp);
                    }
                    if (eb) eb->Release();
                }
            }
            deser->Release();
        }
    }
    return orig(d, nodeMask, blob, blobLen, riid, pp);
}

static std::string extractFsr4Name(const void* bc, size_t len) {
    if (!bc || len < 32) return "";
    const char* p = static_cast<const char*>(bc);
    for (size_t i = 0; i + 28 <= len; ++i) {
        if (memcmp(p + i, "fsr4_model_v07_fp8_no_scale_", 28) == 0) {
            size_t e = i;
            while (e < len && p[e] >= 33 && p[e] < 127 && e - i < 80) ++e;
            return std::string(p + i, e - i);
        }
    }
    return "";
}

static bool isMissedTargetName(const std::string& nm) {
    return nm == "fsr4_model_v07_fp8_no_scale_prepass" ||
           nm == "fsr4_model_v07_fp8_no_scale_postpass" ||
           nm == "fsr4_model_v07_fp8_no_scale_pass1" ||
           nm == "fsr4_model_v07_fp8_no_scale_pass2" ||
           nm == "fsr4_model_v07_fp8_no_scale_pass3" ||
           nm == "fsr4_model_v07_fp8_no_scale_pass4" ||
           nm == "fsr4_model_v07_fp8_no_scale_pass5" ||
           nm == "fsr4_model_v07_fp8_no_scale_pass6" ||
           nm == "fsr4_model_v07_fp8_no_scale_pass7" ||
           nm == "fsr4_model_v07_fp8_no_scale_pass8" ||
           nm == "fsr4_model_v07_fp8_no_scale_pass9" ||
           nm == "fsr4_model_v07_fp8_no_scale_pass10" ||
           nm == "fsr4_model_v07_fp8_no_scale_pass11" ||
           nm == "fsr4_model_v07_fp8_no_scale_pass12";
}

static HRESULT STDMETHODCALLTYPE hkCreateComputePSO(
    ID3D12Device* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp) {
    auto orig = getOrigCPO(d);
    if (!orig) return E_FAIL;
    if (t_inFfxCall == 0) return orig(d, desc, riid, pp);

    if (t_inFfxCall > 0 && !t_forceStock && !g_shaderCache.empty() && desc && desc->CS.pShaderBytecode && desc->CS.BytecodeLength > 0) {
        ShaderKey key{ fsr4opt::fnv1a64(desc->CS.pShaderBytecode, desc->CS.BytecodeLength),
                       static_cast<uint32_t>(desc->CS.BytecodeLength), t_useModelA, 0u };
        auto it = g_shaderCache.find(key);
        if (it != g_shaderCache.end()) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC mod = *desc;
            mod.CS.pShaderBytecode = it->second.bytecode.data();
            mod.CS.BytecodeLength  = it->second.bytecode.size();
            HRESULT hr = orig(d, &mod, riid, pp);
            if (SUCCEEDED(hr)) {
                ++t_patchedCount;
                if (g_hasTurboOdd && pp && *pp) {
                    auto* psoPtr = reinterpret_cast<ID3D12PipelineState*>(*pp);
                    if (it->second.flags & fsr4opt::FLAG_TURBO_SKIP_ODD) {
                        t_newTurbo.addSkip(psoPtr);
                        if (t_activeSrMode >= 1) t_activeTurbo.addSkip(psoPtr);
                    } else {
                        ShaderKey oddKey{ key.hash, key.size, key.modelA, 1u };
                        ShaderKey liteKey{ key.hash, key.size, key.modelA, 2u };
                        auto oit = g_shaderCache.find(oddKey);
                        auto lit = g_hasLite ? g_shaderCache.find(liteKey) : g_shaderCache.end();
                        ID3D12PipelineState* oddPso = nullptr;
                        ID3D12PipelineState* litePso = nullptr;
                        bool oddHalfX = false, liteHalfX = false, liteHalfY = false;
                        if (oit != g_shaderCache.end()) {
                            D3D12_COMPUTE_PIPELINE_STATE_DESC oddDesc = *desc;
                            oddDesc.CS.pShaderBytecode = oit->second.bytecode.data();
                            oddDesc.CS.BytecodeLength  = oit->second.bytecode.size();
                            if (SUCCEEDED(orig(d, &oddDesc, IID_PPV_ARGS(&oddPso))) && oddPso) {
                                oddHalfX = (oit->second.flags & fsr4opt::FLAG_TURBO_HALF_X) != 0;
                            }
                        }
                        if (lit != g_shaderCache.end()) {
                            D3D12_COMPUTE_PIPELINE_STATE_DESC liteDesc = *desc;
                            liteDesc.CS.pShaderBytecode = lit->second.bytecode.data();
                            liteDesc.CS.BytecodeLength  = lit->second.bytecode.size();
                            if (SUCCEEDED(orig(d, &liteDesc, IID_PPV_ARGS(&litePso))) && litePso) {
                                liteHalfX = (lit->second.flags & fsr4opt::FLAG_TURBO_HALF_X) != 0;
                                liteHalfY = (lit->second.flags & fsr4opt::FLAG_TURBO_HALF_Y) != 0;
                            }
                        } else if (g_hasLite && oddPso && oit != g_shaderCache.end()) {
                            litePso = oddPso;
                            liteHalfX = oddHalfX;
                            liteHalfY = (oit->second.flags & fsr4opt::FLAG_TURBO_HALF_Y) != 0;
                        }
                        if (oddPso || litePso) {
                            t_newTurbo.addSwap(psoPtr, oddPso, oddHalfX, litePso, liteHalfX, liteHalfY);
                            if (t_activeSrMode >= 1 && t_activeTurbo.nSwaps < TurboPsoTable::MAX_SWAPS) {
                                t_activeTurbo.swaps[t_activeTurbo.nSwaps++] = { psoPtr, oddPso, litePso, oddHalfX, liteHalfX, liteHalfY };
                            }
                        }
                    }
                }
                return hr;
            }
            ++t_fallbackCount;
            logMsg("[FSR4-OPT] CPO fallback for %s (hr=0x%08lX)\n", it->second.name.c_str(), hr);
        } else {
            std::string miss = extractFsr4Name(desc->CS.pShaderBytecode, desc->CS.BytecodeLength);
            if (isMissedTargetName(miss)) {
                ++t_missedCount;
                logMsg("[FSR4-OPT] MISSED target shader %s (hash=0x%016llX size=%u) -> using stock.\n",
                    miss.c_str(), static_cast<unsigned long long>(key.hash), key.size);
            }
            if (g_hasTurboOdd && miss.rfind("fsr4_model_", 0) == 0 &&
                miss.size() > 5 && miss.compare(miss.size() - 5, 5, "_post") == 0) {
                HRESULT hr = orig(d, desc, riid, pp);
                if (SUCCEEDED(hr) && pp && *pp) {
                    auto* psoPtr = reinterpret_cast<ID3D12PipelineState*>(*pp);
                    t_newTurbo.addSkip(psoPtr);
                    if (t_activeSrMode >= 1) t_activeTurbo.addSkip(psoPtr);
                }
                return hr;
            }
        }
    }
    return orig(d, desc, riid, pp);
}

static HRESULT STDMETHODCALLTYPE hkCreatePSO2(
    ID3D12Device2* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** pp) {
    auto orig = getOrigPO2(d);
    if (!orig) return E_FAIL;
    if (t_inFfxCall == 0) return orig(d, desc, riid, pp);

    if (t_inFfxCall > 0 && !t_forceStock && !g_shaderCache.empty() && desc && desc->pPipelineStateSubobjectStream && desc->SizeInBytes >= 24) {
        std::vector<uint8_t> copy(
            static_cast<const uint8_t*>(desc->pPipelineStateSubobjectStream),
            static_cast<const uint8_t*>(desc->pPipelineStateSubobjectStream) + desc->SizeInBytes);
        uint8_t* p = copy.data();
        uint8_t* end = p + copy.size();
        const CachedShader* matched = nullptr;
        ShaderKey matchedKey{};
        size_t csOff = 0;
        bool isAuxPostSkip = false;

        while (p + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= end) {
            auto st = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(p);
            if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS && p + 8 + sizeof(D3D12_SHADER_BYTECODE) <= end) {
                auto* bc = reinterpret_cast<D3D12_SHADER_BYTECODE*>(p + 8);
                if (bc->pShaderBytecode && bc->BytecodeLength > 0) {
                    ShaderKey key{ fsr4opt::fnv1a64(bc->pShaderBytecode, bc->BytecodeLength),
                                   static_cast<uint32_t>(bc->BytecodeLength), t_useModelA, 0u };
                    auto it = g_shaderCache.find(key);
                    if (it != g_shaderCache.end()) {
                        bc->pShaderBytecode = it->second.bytecode.data();
                        bc->BytecodeLength  = it->second.bytecode.size();
                        matched = &it->second;
                        matchedKey = key;
                        csOff = static_cast<size_t>((p + 8) - copy.data());
                    } else {
                        std::string miss = extractFsr4Name(bc->pShaderBytecode, bc->BytecodeLength);
                        if (isMissedTargetName(miss)) {
                            ++t_missedCount;
                            logMsg("[FSR4-OPT] PO2 MISSED target shader %s (hash=0x%016llX size=%u) -> using stock.\n",
                                miss.c_str(), static_cast<unsigned long long>(key.hash), key.size);
                        }
                        if (g_hasTurboOdd && miss.rfind("fsr4_model_", 0) == 0 &&
                            miss.size() > 5 && miss.compare(miss.size() - 5, 5, "_post") == 0) {
                            isAuxPostSkip = true;
                        }
                    }
                }
                break;
            }
            p += 8;
        }
        if (isAuxPostSkip) {
            HRESULT hr = orig(d, desc, riid, pp);
            if (SUCCEEDED(hr) && pp && *pp) {
                auto* psoPtr = reinterpret_cast<ID3D12PipelineState*>(*pp);
                t_newTurbo.addSkip(psoPtr);
                if (t_activeSrMode >= 1) t_activeTurbo.addSkip(psoPtr);
            }
            return hr;
        }
        if (matched) {
            D3D12_PIPELINE_STATE_STREAM_DESC nd{ copy.size(), copy.data() };
            HRESULT hr = orig(d, &nd, riid, pp);
            if (SUCCEEDED(hr)) {
                ++t_patchedCount;
                if (g_hasTurboOdd && pp && *pp) {
                    auto* psoPtr = reinterpret_cast<ID3D12PipelineState*>(*pp);
                    if (matched->flags & fsr4opt::FLAG_TURBO_SKIP_ODD) {
                        t_newTurbo.addSkip(psoPtr);
                        if (t_activeSrMode >= 1) t_activeTurbo.addSkip(psoPtr);
                    } else {
                        ShaderKey oddKey{ matchedKey.hash, matchedKey.size, matchedKey.modelA, 1u };
                        ShaderKey liteKey{ matchedKey.hash, matchedKey.size, matchedKey.modelA, 2u };
                        auto oit = g_shaderCache.find(oddKey);
                        auto lit = g_hasLite ? g_shaderCache.find(liteKey) : g_shaderCache.end();
                        ID3D12PipelineState* oddPso = nullptr;
                        ID3D12PipelineState* litePso = nullptr;
                        bool oddHalfX = false, liteHalfX = false, liteHalfY = false;
                        auto* mutBc = reinterpret_cast<D3D12_SHADER_BYTECODE*>(copy.data() + csOff);
                        if (oit != g_shaderCache.end()) {
                            mutBc->pShaderBytecode = oit->second.bytecode.data();
                            mutBc->BytecodeLength  = oit->second.bytecode.size();
                            if (SUCCEEDED(orig(d, &nd, IID_PPV_ARGS(&oddPso))) && oddPso) {
                                oddHalfX = (oit->second.flags & fsr4opt::FLAG_TURBO_HALF_X) != 0;
                            }
                        }
                        if (lit != g_shaderCache.end()) {
                            mutBc->pShaderBytecode = lit->second.bytecode.data();
                            mutBc->BytecodeLength  = lit->second.bytecode.size();
                            if (SUCCEEDED(orig(d, &nd, IID_PPV_ARGS(&litePso))) && litePso) {
                                liteHalfX = (lit->second.flags & fsr4opt::FLAG_TURBO_HALF_X) != 0;
                                liteHalfY = (lit->second.flags & fsr4opt::FLAG_TURBO_HALF_Y) != 0;
                            }
                        } else if (g_hasLite && oddPso && oit != g_shaderCache.end()) {
                            litePso = oddPso;
                            liteHalfX = oddHalfX;
                            liteHalfY = (oit->second.flags & fsr4opt::FLAG_TURBO_HALF_Y) != 0;
                        }
                        if (oddPso || litePso) {
                            t_newTurbo.addSwap(psoPtr, oddPso, oddHalfX, litePso, liteHalfX, liteHalfY);
                            if (t_activeSrMode >= 1 && t_activeTurbo.nSwaps < TurboPsoTable::MAX_SWAPS) {
                                t_activeTurbo.swaps[t_activeTurbo.nSwaps++] = { psoPtr, oddPso, litePso, oddHalfX, liteHalfX, liteHalfY };
                            }
                        }
                    }
                }
                return hr;
            }
            ++t_fallbackCount;
            logMsg("[FSR4-OPT] PO2 fallback for %s (hr=0x%08lX)\n", matched->name.c_str(), hr);
        }
    }
    return orig(d, desc, riid, pp);
}

static bool isRdna4PciDevice(uint32_t vendorId, uint32_t deviceId) {
    if (vendorId != 0x1002u) return false;
    // Navi 44 / Navi 48 (RDNA 4 RX 9000 series: RX 9060 / 9070 / 9070 XT)
    return (deviceId >= 0x7550u && deviceId <= 0x759Fu);
}

static bool detectRdna4Device(ID3D12Device* dev) {
    if (!dev) return g_isRdna4Native.load(std::memory_order_acquire);
    if (g_rdna4Checked.load(std::memory_order_acquire)) {
        return g_isRdna4Native.load(std::memory_order_acquire);
    }
    typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(REFIID, void**);
    HMODULE hDxgi = GetModuleHandleA("dxgi.dll");
    if (!hDxgi) hDxgi = LoadLibraryA("dxgi.dll");
    auto pCreateFac = hDxgi ? reinterpret_cast<PFN_CreateDXGIFactory1>(GetProcAddress(hDxgi, "CreateDXGIFactory1")) : nullptr;
    bool isR4 = false;
    if (pCreateFac) {
        IDXGIFactory4* fac = nullptr;
        if (SUCCEEDED(pCreateFac(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&fac))) && fac) {
            LUID luid = dev->GetAdapterLuid();
            IDXGIAdapter1* adp = nullptr;
            if (SUCCEEDED(fac->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adp))) && adp) {
                DXGI_ADAPTER_DESC1 ad{};
                if (SUCCEEDED(adp->GetDesc1(&ad))) {
                    isR4 = isRdna4PciDevice(ad.VendorId, ad.DeviceId);
                    if (isR4) {
                        std::string gpuName = wideToUtf8(ad.Description);
                        logMsg("[FSR4-OPT] RDNA 4 GPU detected (0x%04X:0x%04X, %s) -> Native FP8 passthrough mode (zero shader patching; Monolithic FSR 4.1.2 upgrade & RCAS active).\n",
                            ad.VendorId, ad.DeviceId, gpuName.c_str());
                    }
                }
                adp->Release();
            }
            fac->Release();
        }
    }
    g_isRdna4Native.store(isR4, std::memory_order_release);
    g_rdna4Checked.store(true, std::memory_order_release);
    return isR4;
}

static void hookDevice(ID3D12Device* dev) {
    if (!dev || g_shaderCache.empty() || g_isRdna4Native.load(std::memory_order_acquire)) return;
    void** vt = *reinterpret_cast<void***>(dev);
    std::lock_guard<std::mutex> lk(g_hookMtx);
    if (g_vtableHooks.find(vt) != g_vtableHooks.end()) return;

    // Check if device supports ID3D12Device2 (vtable slot 47)
    ID3D12Device2* dev2 = nullptr;
    bool hasDev2 = SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev2))) && dev2 != nullptr;
    void** vt2 = hasDev2 ? *reinterpret_cast<void***>(dev2) : nullptr;
    if (dev2) dev2->Release();

    DWORD oldP = 0;
    size_t patchSlots = (hasDev2 && vt2 == vt) ? 52 : 20;
    if (!VirtualProtect(vt, patchSlots * sizeof(void*), PAGE_READWRITE, &oldP)) return;

    DeviceHookEntry entry{};
    entry.origCPO     = reinterpret_cast<PFN_CreateComputePSO>(vt[11]);
    entry.origRootSig = reinterpret_cast<PFN_CreateRootSig>(vt[16]);
    if (hasDev2 && vt2 == vt) {
        entry.origPO2 = reinterpret_cast<PFN_CreatePSO2>(vt[47]);
    }
    g_vtableHooks[vt] = entry;
    if (g_fastVt.load(std::memory_order_relaxed) == nullptr) {
        g_fastOrigCPO.store(entry.origCPO, std::memory_order_relaxed);
        g_fastOrigRootSig.store(entry.origRootSig, std::memory_order_relaxed);
        g_fastOrigPO2.store(entry.origPO2, std::memory_order_relaxed);
        g_fastVt.store(vt, std::memory_order_release);
    }

    InterlockedExchangePointer(&vt[11], reinterpret_cast<void*>(hkCreateComputePSO));
    if (g_needsAmdExt) {
        InterlockedExchangePointer(&vt[16], reinterpret_cast<void*>(hkCreateRootSig));
    }
    if (hasDev2 && vt2 == vt) {
        InterlockedExchangePointer(&vt[47], reinterpret_cast<void*>(hkCreatePSO2));
    }
    VirtualProtect(vt, patchSlots * sizeof(void*), oldP, &oldP);
}

static inline PFN_ClDispatch getOrigClDispatch(void* clObj) {
    auto fn = g_primOrigClDispatch.load(std::memory_order_acquire);
    const int ovCnt = g_clVtOverrideCount.load(std::memory_order_relaxed);
    if (ovCnt > 0) {
        std::atomic_thread_fence(std::memory_order_acquire);
        void** vt = *reinterpret_cast<void***>(clObj);
        for (int i = 0; i < ovCnt; ++i) {
            if (g_clVtOverrides[i].vt == vt) {
                return g_clVtOverrides[i].origDispatch.load(std::memory_order_acquire);
            }
        }
    }
    return fn;
}

static inline PFN_ClSetPSO getOrigClSetPSO(void* clObj) {
    auto fn = g_primOrigClSetPSO.load(std::memory_order_acquire);
    const int ovCnt = g_clVtOverrideCount.load(std::memory_order_relaxed);
    if (ovCnt > 0) {
        std::atomic_thread_fence(std::memory_order_acquire);
        void** vt = *reinterpret_cast<void***>(clObj);
        for (int i = 0; i < ovCnt; ++i) {
            if (g_clVtOverrides[i].vt == vt) {
                return g_clVtOverrides[i].origSetPSO.load(std::memory_order_acquire);
            }
        }
    }
    return fn;
}

static void STDMETHODCALLTYPE hkClSetPSO(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso) {
    auto orig = getOrigClSetPSO(cl);
    if (!orig) return;
    const int mode = t_activeSrMode;
    if (mode <= 0) {
        orig(cl, pso);
        return;
    }
    for (uint32_t i = 0; i < t_activeTurbo.nSwaps; ++i) {
        const auto& sw = t_activeTurbo.swaps[i];
        if (sw.evenPso == pso) {
            ID3D12PipelineState* target = (mode == 2 && sw.litePso) ? sw.litePso : sw.oddPso;
            if (target) {
                t_skipNextDispatch = false;
                if (mode == 2 && sw.litePso) {
                    t_halfDispatchX = sw.liteHalfX;
                    t_halfDispatchY = sw.liteHalfY;
                } else {
                    t_halfDispatchX = sw.oddHalfX;
                    t_halfDispatchY = false;
                }
                orig(cl, target);
                return;
            }
            break;
        }
    }
    for (uint32_t i = 0; i < t_activeTurbo.nSkips; ++i) {
        if (t_activeTurbo.skips[i] == pso) {
            t_skipNextDispatch = true;
            t_halfDispatchX = false;
            t_halfDispatchY = false;
            return;
        }
    }
    t_skipNextDispatch = false;
    t_halfDispatchX = false;
    t_halfDispatchY = false;
    orig(cl, pso);
}

static void STDMETHODCALLTYPE hkClDispatch(ID3D12GraphicsCommandList* cl, UINT x, UINT y, UINT z) {
    if (t_activeSrMode >= 1) {
        if (t_skipNextDispatch) return;
        if (t_halfDispatchX) x = (x + 1u) >> 1u;
        if (t_halfDispatchY) y = (y + 1u) >> 1u;
    }
    auto orig = getOrigClDispatch(cl);
    if (orig) orig(cl, x, y, z);
}

static void hookCmdList(ID3D12GraphicsCommandList* cl) {
    if (!cl || !g_hasTurboOdd) return;
    void** vt = *reinterpret_cast<void***>(cl);
    if (!vt) return;

    // 1. Lock-free live slot check (zero VirtualProtect, zero mutex; catches dynamic vtable reuse & Reset swaps!)
    auto curDisp = reinterpret_cast<PFN_ClDispatch>(vt[14]);
    auto curPso  = reinterpret_cast<PFN_ClSetPSO>(vt[25]);
    if (curDisp == &hkClDispatch && curPso == &hkClSetPSO) return;
    if (curDisp == &hkClDispatch || curPso == &hkClSetPSO) return;
    if (!curDisp || !curPso) return;

    std::lock_guard<std::mutex> lk(g_clHookMtx);
    curDisp = reinterpret_cast<PFN_ClDispatch>(vt[14]);
    curPso  = reinterpret_cast<PFN_ClSetPSO>(vt[25]);
    if (curDisp == &hkClDispatch || curPso == &hkClSetPSO || !curDisp || !curPso) return;

    // If we already hooked this vt earlier and its slots now point to ANOTHER wrapper (e.g. NoExcuse-FG / Steam / RTSS)
    // rather than the raw D3D12 functions we originally saved, our hook is STILL live underneath -> never double-hook!
    auto hit = g_hookedClVts.find(vt);
    if (hit != g_hookedClVts.end()) {
        if (curDisp != hit->second.first || curPso != hit->second.second) {
            return;
        }
    }

    auto primDisp = g_primOrigClDispatch.load(std::memory_order_relaxed);
    auto primPso  = g_primOrigClSetPSO.load(std::memory_order_relaxed);
    const int ovCnt = g_clVtOverrideCount.load(std::memory_order_relaxed);
    bool isSharedFn = false;

    if (!primDisp || !primPso) {
        g_primOrigClDispatch.store(curDisp, std::memory_order_release);
        g_primOrigClSetPSO.store(curPso, std::memory_order_release);
        isSharedFn = true;
    } else if (curDisp == primDisp && curPso == primPso) {
        isSharedFn = true;
        for (int i = 0; i < ovCnt; ++i) {
            if (g_clVtOverrides[i].vt == vt) {
                g_clVtOverrides[i].origDispatch.store(curDisp, std::memory_order_release);
                g_clVtOverrides[i].origSetPSO.store(curPso, std::memory_order_release);
                break;
            }
        }
    } else {
        int found = -1;
        for (int i = 0; i < ovCnt; ++i) {
            if (g_clVtOverrides[i].vt == vt) {
                g_clVtOverrides[i].origDispatch.store(curDisp, std::memory_order_release);
                g_clVtOverrides[i].origSetPSO.store(curPso, std::memory_order_release);
                found = i;
                break;
            }
        }
        if (found < 0) {
            if (ovCnt >= MAX_CL_VT_OVERRIDES) {
                logMsg("[FSR4-OPT] WARNING: CL hook override table full (vt=%p disp=%p pso=%p)\n",
                    vt, reinterpret_cast<void*>(curDisp), reinterpret_cast<void*>(curPso));
                return;
            }
            g_clVtOverrides[ovCnt].vt = vt;
            g_clVtOverrides[ovCnt].origDispatch.store(curDisp, std::memory_order_release);
            g_clVtOverrides[ovCnt].origSetPSO.store(curPso, std::memory_order_release);
            g_clVtOverrideCount.store(ovCnt + 1, std::memory_order_release);
        }
    }

    DWORD oldP = 0;
    if (!VirtualProtect(&vt[14], 16 * sizeof(void*), PAGE_READWRITE, &oldP)) return;
    InterlockedExchangePointer(&vt[14], reinterpret_cast<void*>(hkClDispatch));
    InterlockedExchangePointer(&vt[25], reinterpret_cast<void*>(hkClSetPSO));
    if (oldP != PAGE_READWRITE) {
        VirtualProtect(&vt[14], 16 * sizeof(void*), oldP, &oldP);
    }

    g_hookedClVts[vt] = { curDisp, curPso };
    const uint64_t patchNum = g_clHookPatchCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (patchNum <= 8 || !isSharedFn) {
        logMsg("[FSR4-OPT] Installed lock-free CL hook #%llu (vt=%p sharedFn=%d overrides=%d)\n",
            static_cast<unsigned long long>(patchNum), vt, isSharedFn ? 1 : 0,
            g_clVtOverrideCount.load(std::memory_order_relaxed));
    }
}

static inline bool isUpscaleType(uint64_t t) {
    return (t & 0xFFFF0000ULL) == 0x00010000ULL;
}

static bool isUpscaleChain(const ffxApiHeader* h) {
    for (int depth = 0; h != nullptr && depth < 16; h = h->pNext, ++depth) {
        if (isUpscaleType(h->type)) return true;
    }
    return false;
}

static bool isSrContext(ffxContext* context) {
    if (!context || !*context) return false;
    void* p = *context;
    if (p == g_fastCtx.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lk(g_ctxMtx);
    return g_ctxInfo.find(p) != g_ctxInfo.end();
}

extern "C" {

int NoExcuseSR_HasTurbo();
int NoExcuseSR_GetMode();
int NoExcuseSR_SetMode(int mode);
int NoExcuseSR_IsActive();
int NoExcuseSR_GetSharpness();
int NoExcuseSR_SetSharpness(int pct);
int NoExcuseSR_GetGameSharpness();

ffxReturnCode_t ffxConfigure(ffxContext* context, const ffxConfigureDescHeader* desc) {
    if (!ensureInit()) return 1;
    if (g_monolithicMode) {
        if (desc && desc->type == FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG) {
            uint64_t effId = reinterpret_cast<const ffxConfigureDescGlobalDebug*>(desc)->effectId;
            if (effId == 0ULL) {
                ffxReturnCode_t r1 = g_hostConfigure ? g_hostConfigure(context, desc) : 0;
                ffxReturnCode_t r2 = g_origConfigure ? g_origConfigure(context, desc) : 0;
                return (r2 == 0) ? r1 : r2;
            }
            if (!isUpscaleType(effId)) {
                return g_hostConfigure ? g_hostConfigure(context, desc) : 1;
            }
        } else if (!isUpscaleChain(desc) && !isSrContext(context)) {
            return g_hostConfigure ? g_hostConfigure(context, desc) : 1;
        }
    }
    return g_origConfigure ? g_origConfigure(context, desc) : 1;
}

ffxReturnCode_t ffxCreateContext(ffxContext* context, ffxCreateContextDescHeader* desc, const ffxAllocationCallbacks* memCb) {
    if (!ensureInit()) return 1;
    if (g_monolithicMode && !isUpscaleChain(desc)) {
        return g_hostCreateContext ? g_hostCreateContext(context, desc, memCb) : 1;
    }
    if (!g_origCreateContext) return 1;

    ID3D12Device* dev = nullptr;
    uint32_t maxRw = 0, maxRh = 0, maxUw = 0, maxUh = 0;
    bool isDrs = false;
    bool isHdr = false;
    bool hasOverrideVer = false;
    ffxCreateContextDescUpscale upCopy{};
    ffxCreateBackendDX12Desc    bkCopy{};
    bool hasUp = false, hasBk = false, hasUnknownNode = false;
    for (ffxApiHeader* h = desc; h != nullptr; h = h->pNext) {
        if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12) {
            bkCopy = *reinterpret_cast<ffxCreateBackendDX12Desc*>(h);
            dev = bkCopy.device;
            hasBk = true;
        } else if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE) {
            upCopy = *reinterpret_cast<ffxCreateContextDescUpscale*>(h);
            maxRw = upCopy.maxRenderSize.width;  maxRh = upCopy.maxRenderSize.height;
            maxUw = upCopy.maxUpscaleSize.width; maxUh = upCopy.maxUpscaleSize.height;
            isDrs = (upCopy.flags & FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION) != 0;
            isHdr = (upCopy.flags & FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE) != 0 &&
                    (upCopy.flags & FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE) == 0;
            hasUp = true;
        } else if (h->type == FFX_API_DESC_TYPE_OVERRIDE_VERSION) {
            hasOverrideVer = true;
        } else {
            hasUnknownNode = true;
        }
    }
    // Strip legacy FSR 3.1.x OVERRIDE_VERSION nodes so fsr412_core.dll automatically upgrades monolithic/older games to FSR 4.1.2!
    ffxCreateContextDescHeader* effectiveDesc = desc;
    if (hasOverrideVer) {
        if (desc && desc->type == FFX_API_DESC_TYPE_OVERRIDE_VERSION && desc->pNext) {
            effectiveDesc = desc->pNext;
        } else if (hasUp && hasBk && !hasUnknownNode) {
            upCopy.header.pNext = &bkCopy.header;
            bkCopy.header.pNext = nullptr;
            effectiveDesc = &upCopy.header;
        }
    }
    bool isRdna4 = false;
    if (dev) {
        isRdna4 = detectRdna4Device(dev);
        if (!isRdna4) hookDevice(dev);
        sr_ov::StandaloneOverlay::instance().bindCallbacks(
            NoExcuseSR_GetMode, NoExcuseSR_SetMode, NoExcuseSR_HasTurbo,
            NoExcuseSR_GetSharpness, NoExcuseSR_SetSharpness, NoExcuseSR_GetGameSharpness);
    }

    auto isUltraPerfRatio = [&](uint32_t rw, uint32_t rh, uint32_t uw, uint32_t uh) -> uint32_t {
        if (isDrs || rw == 0 || rh == 0 || uw == 0 || uh == 0) return 0u;
        float rx = static_cast<float>(uw) / static_cast<float>(rw);
        float ry = static_cast<float>(uh) / static_cast<float>(rh);
        return (rx >= 2.985f || ry >= 2.985f) ? 1u : 0u;
    };

    ++t_inFfxCall;
    t_patchedCount = 0;
    t_missedCount = 0;
    t_fallbackCount = 0;
    t_forceStock = isRdna4;
    t_useModelA = isUltraPerfRatio(maxRw, maxRh, maxUw, maxUh);
    t_newTurbo = {};
    ffxReturnCode_t rc = g_origCreateContext(context, effectiveDesc, memCb);
    if (rc != 0 && effectiveDesc != desc) {
        rc = g_origCreateContext(context, desc, memCb);
    }
    int patched = t_patchedCount;
    int missed = t_missedCount;
    int fallback = t_fallbackCount;
    TurboPsoTable createdTurbo = t_newTurbo;
    t_newTurbo = {};
    --t_inFfxCall;

    // Atomic all-or-nothing guard: NoExcuse-SR uses per-channel ScratchBuffer scales across all 14 passes,
    // so never allow a partially-patched context (e.g. unknown shader version/flags) to mix Stock & NoExcuse scales!
    if (rc == 0 && patched > 0 && (missed > 0 || fallback > 0) && context && *context && g_origDestroyContext) {
        createdTurbo.releaseOwned();
        logMsg("[FSR4-OPT] ATOMIC ROLLBACK: partial patch detected (%d patched, %d missed, %d fallback) -> recreating clean 100%% Stock context.\n",
            patched, missed, fallback);
        g_origDestroyContext(context, memCb);
        *context = nullptr;
        ++t_inFfxCall;
        t_forceStock = true;
        rc = g_origCreateContext(context, desc, memCb);
        t_forceStock = false;
        --t_inFfxCall;
        if (rc == 0 && *context) {
            ContextInfo ci{};
            ci.maxUpW = maxUw; ci.maxUpH = maxUh; ci.stockOnly = true; ci.isDrs = isDrs;
            std::lock_guard<std::mutex> lk(g_ctxMtx);
            g_ctxInfo[*context] = ci;
            g_fastCtxPacked.store(packCtxInfo(ci), std::memory_order_relaxed);
            g_fastCtx.store(*context, std::memory_order_release);
        }
        return rc;
    }

    if (rc == 0 && context && *context) {
        ContextInfo ci{};
        ci.maxUpW = maxUw; ci.maxUpH = maxUh; ci.stockOnly = isRdna4; ci.isDrs = isDrs; ci.isHdr = isHdr;
        ci.turbo = createdTurbo;
        std::lock_guard<std::mutex> lk(g_ctxMtx);
        g_ctxInfo[*context] = ci;
        g_fastCtxPacked.store(packCtxInfo(ci), std::memory_order_relaxed);
        g_fastCtx.store(*context, std::memory_order_release);
    } else {
        createdTurbo.releaseOwned();
    }
    if (rc == 0 && patched > 0) {
        const int mNow = g_hasTurboOdd ? g_srMode.load(std::memory_order_acquire) : 0;
        const char* mLbl = (mNow == 2 && g_hasLite) ? "FSR4- Lite" : (mNow >= 1 ? "FSR4-" : "FSR4+");
        logMsg("[FSR4-OPT] ffxCreateContext succeeded: patched %d optimized shaders (backend=%s, model=%s, activeMode=%s, 0 missed).\n",
            patched, g_needsAmdExt ? "WMMA+DP4A" : "Unified-DP4A+FP16", t_useModelA ? "A-3x" : "B",
            mLbl);
    }
    return rc;
}

ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks* memCb) {
    if (!ensureInit()) return 1;
    if (g_monolithicMode && (!context || !*context || !isSrContext(context))) {
        return g_hostDestroyContext ? g_hostDestroyContext(context, memCb) : 1;
    }
    if (!g_origDestroyContext) return 1;
    if (context && *context) {
        std::lock_guard<std::mutex> lk(g_ctxMtx);
        auto it = g_ctxInfo.find(*context);
        if (it != g_ctxInfo.end()) {
            it->second.turbo.releaseOwned();
            g_ctxInfo.erase(it);
        }
        if (g_fastCtx.load(std::memory_order_relaxed) == *context) {
            g_fastCtx.store(nullptr, std::memory_order_release);
        }
        if (g_ctxInfo.empty()) {
            sr_ov::StandaloneOverlay::instance().onContextDestroyed();
        }
    }
    return g_origDestroyContext(context, memCb);
}

ffxReturnCode_t ffxDispatch(ffxContext* context, const ffxDispatchDescHeader* desc) {
    // Fast lock-free routing for Monolithic mode non-Upscaler dispatches (FG/SwapChain/Denoiser)
    if (g_monolithicMode && desc && !isUpscaleChain(desc) && !isSrContext(context)) {
        if (g_hostDispatch) return g_hostDispatch(context, desc);
    }
    if (!ensureInit()) return 1;
    if (g_monolithicMode && !isUpscaleChain(desc) && !isSrContext(context)) {
        return g_hostDispatch ? g_hostDispatch(context, desc) : 1;
    }
    if (!g_origDispatch) return 1;
    uint32_t rw = 0, rh = 0, uw = 0, uh = 0;
    bool ddReset = false;
    bool ddPq = false;
    float ddPreExp = 1.0f;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Resource* outTex = nullptr;
    const ffxApiHeader* ddPrev = nullptr;
    const ffxDispatchDescUpscale* ddPtr = nullptr;
    for (const ffxApiHeader* prev = nullptr, *h = desc; h != nullptr; prev = h, h = h->pNext) {
        if (h->type == FFX_API_DISPATCH_DESC_TYPE_UPSCALE) {
            auto* dd = reinterpret_cast<const ffxDispatchDescUpscale*>(h);
            ddPrev = prev;
            ddPtr = dd;
            rw = dd->renderSize.width;  rh = dd->renderSize.height;
            uw = dd->upscaleSize.width; uh = dd->upscaleSize.height;
            ddReset = dd->reset;
            ddPq = (dd->flags & FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_PQ) != 0;
            ddPreExp = (dd->preExposure > 0.0f) ? dd->preExposure : 1.0f;
            cl = reinterpret_cast<ID3D12GraphicsCommandList*>(dd->commandList);
            outTex = reinterpret_cast<ID3D12Resource*>(dd->output.resource);
            break;
        }
    }

    // Track what RCAS sharpening value the game itself sends, and apply user override non-destructively (including chained pNext!)
    ffxDispatchDescUpscale ddCopy{};
    const ffxDispatchDescHeader* effectiveDispatchDesc = desc;
    ffxApiHeader* splicedPrev = nullptr;
    ffxApiHeader* savedPrevNext = nullptr;
    struct ChainRestoreGuard {
        ffxApiHeader** prevPtr;
        ffxApiHeader** savedPtr;
        ~ChainRestoreGuard() {
            if (*prevPtr) (*prevPtr)->pNext = *savedPtr;
        }
    } chainGuard{ &splicedPrev, &savedPrevNext };
    if (ddPtr) {
        int gamePct = ddPtr->enableSharpening
            ? std::clamp((int)lroundf(std::clamp(ddPtr->sharpness, 0.0f, 1.0f) * 100.0f), 1, 100)
            : 0;
        int prevGame = g_gameSharpness.exchange(gamePct, std::memory_order_relaxed);
        int ovr = g_srSharpness.load(std::memory_order_acquire);
        if (prevGame != gamePct) {
            char ovrBuf[24];
            if (ovr < 0) snprintf(ovrBuf, sizeof(ovrBuf), "Auto");
            else if (ovr == 0) snprintf(ovrBuf, sizeof(ovrBuf), "Off");
            else snprintf(ovrBuf, sizeof(ovrBuf), "%d%%", ovr);
            logMsg("[FSR4-OPT] Game RCAS sharpening detected: %s (raw=%.3f) [NoExcuse override=%s]\n",
                gamePct > 0 ? "ON" : "OFF", ddPtr->sharpness, ovrBuf);
        }
        if (ovr >= 0) {
            ddCopy = *ddPtr;
            ddCopy.enableSharpening = (ovr > 0);
            ddCopy.sharpness = (ovr > 0) ? (ovr * 0.01f) : 0.0f;
            if (!ddPrev) {
                effectiveDispatchDesc = &ddCopy.header;
            } else {
                splicedPrev = const_cast<ffxApiHeader*>(ddPrev);
                savedPrevNext = splicedPrev->pNext;
                splicedPrev->pNext = &ddCopy.header;
            }
        }
    }

    g_lastSrDispatchTick.store(GetTickCount64(), std::memory_order_relaxed);

    ContextInfo ci{};
    int runMode = 0;
    const bool isRdna4 = g_isRdna4Native.load(std::memory_order_acquire);
    const int reqMode = (!isRdna4 && g_hasTurboOdd) ? g_srMode.load(std::memory_order_acquire) : 0;
    const int effMode = (reqMode == 2 && !g_hasLite) ? 1 : reqMode;
    if (effMode <= 0) {
        // Lock-free fast path in FSR4+ (Exact) mode: ZERO mutexes, ZERO CommandList hooks!
        if (context && *context) {
            void* ctxPtr = *context;
            if (ctxPtr == g_fastCtx.load(std::memory_order_acquire)) {
                ci = unpackCtxInfo(g_fastCtxPacked.load(std::memory_order_relaxed));
            } else {
                std::lock_guard<std::mutex> lk(g_ctxMtx);
                auto it = g_ctxInfo.find(ctxPtr);
                if (it != g_ctxInfo.end()) ci = it->second;
            }
        }
    } else {
        if (cl) hookCmdList(cl);
        if (context && *context) {
            std::lock_guard<std::mutex> lk(g_ctxMtx);
            auto it = g_ctxInfo.find(*context);
            if (it != g_ctxInfo.end()) {
                ContextInfo& cref = it->second;
                if (!cref.stockOnly && cref.turbo.nSwaps > 0) {
                    runMode = effMode;
                    t_activeTurbo = cref.turbo;
                }
                ci.maxUpW = cref.maxUpW; ci.maxUpH = cref.maxUpH;
                ci.stockOnly = cref.stockOnly; ci.isDrs = cref.isDrs; ci.isHdr = cref.isHdr;
            }
        }
    }
    if (uw == 0) uw = ci.maxUpW;
    if (uh == 0) uh = ci.maxUpH;

    uint32_t useA = 0u;
    if (!ci.isDrs && rw > 0 && rh > 0 && uw > 0 && uh > 0) {
        float rx = static_cast<float>(uw) / static_cast<float>(rw);
        float ry = static_cast<float>(uh) / static_cast<float>(rh);
        useA = (rx >= 2.985f || ry >= 2.985f) ? 1u : 0u;
    }
    ++t_inFfxCall;
    t_patchedCount = 0;
    t_missedCount = 0;
    t_fallbackCount = 0;
    t_forceStock = ci.stockOnly || isRdna4;
    t_useModelA = useA;
    t_newTurbo = {};
    t_activeSrMode = runMode;
    t_skipNextDispatch = false;
    t_halfDispatchX = false;
    t_halfDispatchY = false;
    ffxReturnCode_t rc = g_origDispatch(context, effectiveDispatchDesc);
    if (splicedPrev) {
        splicedPrev->pNext = savedPrevNext;
        splicedPrev = nullptr;
    }
    t_activeSrMode = 0;
    t_skipNextDispatch = false;
    t_halfDispatchX = false;
    t_halfDispatchY = false;
    int patched = t_patchedCount;
    int missed = t_missedCount;
    TurboPsoTable lazyTurbo = t_newTurbo;
    t_newTurbo = {};
    t_forceStock = false;
    --t_inFfxCall;

    if (g_hasTurboOdd && (lazyTurbo.nSwaps > 0 || lazyTurbo.nSkips > 0)) {
        if (context && *context) {
            std::lock_guard<std::mutex> lk(g_ctxMtx);
            auto it = g_ctxInfo.find(*context);
            if (it != g_ctxInfo.end()) it->second.turbo.mergeFrom(lazyTurbo);
            else lazyTurbo.releaseOwned();
        } else {
            lazyTurbo.releaseOwned();
        }
    }
    if (rc == 0 && (patched > 0 || missed > 0)) {
        const int mNow = g_hasTurboOdd ? g_srMode.load(std::memory_order_acquire) : 0;
        const char* mLbl = (mNow == 2 && g_hasLite) ? "FSR4- Lite" : (mNow >= 1 ? "FSR4-" : "FSR4+");
        logMsg("[FSR4-OPT] ffxDispatch lazy-init: patched %d optimized shaders (backend=%s, model=%s, activeMode=%s, swaps=%u, skips=%u, %d missed).\n",
            patched, g_needsAmdExt ? "WMMA+DP4A" : "Unified-DP4A+FP16", useA ? "A-3x" : "B",
            mLbl, lazyTurbo.nSwaps, lazyTurbo.nSkips, missed);
    }
    if (rc == 0) {
        sr_ov::StandaloneOverlay::instance().onDispatchTick();
    }
    return rc;
}

ffxReturnCode_t ffxQuery(ffxContext* context, ffxQueryDescHeader* desc) {
    if (!ensureInit()) return 1;
    if (g_monolithicMode) {
        bool routeToSr = false;
        if (desc && desc->type == FFX_API_QUERY_DESC_TYPE_GET_VERSIONS) {
            uint64_t createType = reinterpret_cast<const ffxQueryDescGetVersions*>(desc)->createDescType;
            routeToSr = isUpscaleType(createType) || (desc->pNext && isUpscaleChain(desc->pNext));
        } else if (desc && desc->type == FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION) {
            routeToSr = isSrContext(context) || (desc->pNext && isUpscaleChain(desc->pNext));
        } else {
            routeToSr = isUpscaleChain(desc) || isSrContext(context);
        }
        if (!routeToSr) {
            return g_hostQuery ? g_hostQuery(context, desc) : 1;
        }
    }
    return g_origQuery ? g_origQuery(context, desc) : 1;
}

// Interop C API for live in-game Exact <-> Turbo toggling (used by both NoExcuse-FG unified menu & standalone SR overlay)
int NoExcuseSR_HasTurbo() {
    ensureInit();
    if (g_isRdna4Native.load(std::memory_order_acquire)) return 0;
    return g_hasLite ? 2 : (g_hasTurboOdd ? 1 : 0);
}

int NoExcuseSR_GetMode() {
    ensureInit();
    if (g_isRdna4Native.load(std::memory_order_acquire) || !g_hasTurboOdd) return 0;
    int m = g_srMode.load(std::memory_order_acquire);
    if (m == 2 && !g_hasLite) m = 1;
    return m;
}

int NoExcuseSR_SetMode(int mode) {
    ensureInit();
    if (g_isRdna4Native.load(std::memory_order_acquire)) return 0;
    int maxM = g_hasLite ? 2 : (g_hasTurboOdd ? 1 : 0);
    int eff = (mode < 0) ? 0 : (mode > maxM ? maxM : mode);
    int prev = g_srMode.exchange(eff, std::memory_order_acq_rel);
    if (prev != eff) {
        saveSrModeIni(eff);
        const char* lbl = (eff == 2) ? "FSR4- Lite (Quarter 2x2 Full 12P U-Net)"
                        : (eff == 1) ? "FSR4- (Half-Width Full 12P U-Net)"
                                     : "FSR4+ (Exact Hybrid)";
        logMsg("[FSR4-OPT] Live mode switched to %s.\n", lbl);
    }
    return eff;
}

int NoExcuseSR_IsActive() {
    uint64_t last = g_lastSrDispatchTick.load(std::memory_order_relaxed);
    return (last != 0 && (GetTickCount64() - last) < 3000ULL) ? 1 : 0;
}

int NoExcuseSR_GetSharpness() {
    ensureInit();
    return g_srSharpness.load(std::memory_order_acquire);
}

int NoExcuseSR_SetSharpness(int pct) {
    ensureInit();
    int eff = (pct < 0) ? -1 : std::clamp(pct, 0, 100);
    int prev = g_srSharpness.exchange(eff, std::memory_order_acq_rel);
    if (prev != eff) {
        saveSrSharpnessIni(eff);
        if (eff < 0) logMsg("[FSR4-OPT] Live RCAS sharpness override set to Auto (game default).\n");
        else if (eff == 0) logMsg("[FSR4-OPT] Live RCAS sharpness override set to OFF.\n");
        else logMsg("[FSR4-OPT] Live RCAS sharpness override set to %d%%.\n", eff);
    }
    return eff;
}

int NoExcuseSR_GetGameSharpness() {
    return g_gameSharpness.load(std::memory_order_relaxed);
}

// Versioned data-driven menu C ABI v1 (eliminates cross-repo updates when SR adds/edits rows)
static constexpr int NE_SR_MENU_MAX_ROWS = 6;

enum NoExcuseMenuRowKind : uint32_t {
    NE_MENU_KIND_SEGMENTS = 0, // 2..4 segmented pills (optLabels[0..optCount-1], activeOpt)
    NE_MENU_KIND_STEPPER  = 1, // [-] [valueText] [+] + optional [resetLabel]
    NE_MENU_KIND_TOGGLE   = 2, // [toggle switch] [valueText] (activeOpt: 0=Off, 1=On)
};

enum NoExcuseMenuAction : int32_t {
    NE_MENU_ACT_LEFT       = 0, // Left arrow or '-' button
    NE_MENU_ACT_RIGHT      = 1, // Right arrow or '+' button
    NE_MENU_ACT_ENTER      = 2, // Enter key, toggle click, or stepper value pill click (param=1 for click, 0 for key)
    NE_MENU_ACT_RESET      = 3, // Optional reset/Auto button click (STEPPER)
    NE_MENU_ACT_SELECT_OPT = 4, // Direct segmented pill click (param = option index 0..3)
    NE_MENU_ACT_DIGIT      = 5, // Digit key pressed (param = 0..9)
};

enum NoExcuseMenuAccent : uint8_t {
    NE_MENU_ACCENT_AUTO = 0, // Default (pink/cyan/gold per option)
    NE_MENU_ACCENT_PINK = 1,
    NE_MENU_ACCENT_CYAN = 2,
    NE_MENU_ACCENT_GOLD = 3,
};

struct NoExcuseMenuRowV1 {
    uint32_t structSize;        // sizeof(NoExcuseMenuRowV1) == 272
    uint32_t kind;              // NoExcuseMenuRowKind
    char     label[20];         // Left column label (e.g. "SR Mode", "RCAS")
    char     valueText[40];     // STEPPER center pill text or TOGGLE status text
    char     resetLabel[16];    // Optional STEPPER 4th button (e.g. "Auto"; empty = hidden)
    int32_t  optCount;          // SEGMENTS: 2..4
    int32_t  activeOpt;         // SEGMENTS: active pill idx; TOGGLE: 0/1; STEPPER: <0 auto, 0 off, >0 active
    char     optLabels[4][16];  // SEGMENTS: pill labels
    uint8_t  accent;            // NoExcuseMenuAccent
    uint8_t  resetActive;       // STEPPER: non-zero highlights reset button
    uint8_t  showToastOnChange; // Non-zero: FG shows brief toast when changed
    uint8_t  reserved;
    char     tooltip[112];      // Dynamic footer tooltip (may vary with hoverSub)
};
static_assert(sizeof(NoExcuseMenuRowV1) == 272, "NoExcuseMenuRowV1 ABI size mismatch");

int NoExcuseSR_MenuGetCount() {
    ensureInit();
    const bool hasModeRow = g_hasTurboOdd && !g_isRdna4Native.load(std::memory_order_acquire);
    return (hasModeRow ? 1 : 0) + 1;
}

int NoExcuseSR_MenuGetRow(int index, int hoverSub, NoExcuseMenuRowV1* outRow) {
    ensureInit();
    if (!outRow || outRow->structSize != sizeof(NoExcuseMenuRowV1)) return 0;
    const uint32_t savedSize = outRow->structSize;
    memset(outRow, 0, sizeof(NoExcuseMenuRowV1));
    outRow->structSize = savedSize;

    const bool hasModeRow = g_hasTurboOdd && !g_isRdna4Native.load(std::memory_order_acquire);
    const int rcasIdx = hasModeRow ? 1 : 0;
    if (hasModeRow && index == 0) {
        const int curMode = NoExcuseSR_GetMode();
        const int optCnt  = g_hasLite ? 3 : 2;
        const int showSr  = (hoverSub >= 0 && hoverSub < optCnt) ? hoverSub : curMode;
        outRow->kind = NE_MENU_KIND_SEGMENTS;
        snprintf(outRow->label, sizeof(outRow->label), "SR Mode");
        outRow->optCount = optCnt;
        outRow->activeOpt = curMode;
        snprintf(outRow->optLabels[0], sizeof(outRow->optLabels[0]), "FSR4+");
        snprintf(outRow->optLabels[1], sizeof(outRow->optLabels[1]), "FSR4-");
        if (g_hasLite) snprintf(outRow->optLabels[2], sizeof(outRow->optLabels[2]), "FSR4- Lite");
        outRow->accent = (showSr == 2) ? NE_MENU_ACCENT_GOLD : ((showSr == 1) ? NE_MENU_ACCENT_CYAN : NE_MENU_ACCENT_PINK);
        outRow->showToastOnChange = 1;
        if (showSr == 2) {
            snprintf(outRow->tooltip, sizeof(outRow->tooltip),
                     "FSR4- Lite: Max Performance (Quarter 2x2 12P U-Net, flat frametime)");
        } else if (showSr == 1) {
            snprintf(outRow->tooltip, sizeof(outRow->tooltip),
                     "FSR4-: Better Performance (Half-Width 12P U-Net, flat frametime)");
        } else {
            snprintf(outRow->tooltip, sizeof(outRow->tooltip),
                     "FSR4+: Better than Stock FSR 4 (RDNA 4 FP8), lower GPU time (1080p-4K)");
        }
        return 1;
    }

    if (index == rcasIdx) {
        const int curSh  = NoExcuseSR_GetSharpness();
        const int gameSh = NoExcuseSR_GetGameSharpness();
        outRow->kind = NE_MENU_KIND_STEPPER;
        snprintf(outRow->label, sizeof(outRow->label), "RCAS");
        snprintf(outRow->resetLabel, sizeof(outRow->resetLabel), "Auto");
        outRow->activeOpt = curSh;
        outRow->resetActive = (curSh < 0) ? 1 : 0;
        outRow->accent = NE_MENU_ACCENT_GOLD;
        outRow->showToastOnChange = 0;
        if (curSh < 0) {
            if (gameSh < 0)       snprintf(outRow->valueText, sizeof(outRow->valueText), "Auto");
            else if (gameSh == 0) snprintf(outRow->valueText, sizeof(outRow->valueText), "Auto (Off)");
            else                  snprintf(outRow->valueText, sizeof(outRow->valueText), "Auto (%d%%)", gameSh);
        } else if (curSh == 0) {
            snprintf(outRow->valueText, sizeof(outRow->valueText), "Off (Forced)");
        } else {
            snprintf(outRow->valueText, sizeof(outRow->valueText), "%d%% (RCAS)", curSh);
        }
        if (gameSh < 0) {
            snprintf(outRow->tooltip, sizeof(outRow->tooltip),
                     "FSR RCAS (L/R): Pre-HUD sharpening override (Game: waiting...)");
        } else if (gameSh == 0) {
            snprintf(outRow->tooltip, sizeof(outRow->tooltip),
                     "FSR RCAS (L/R): Pre-HUD sharpening override (Game sends: OFF)");
        } else {
            snprintf(outRow->tooltip, sizeof(outRow->tooltip),
                     "FSR RCAS (L/R): Pre-HUD sharpening override (Game sends: %d%%)", gameSh);
        }
        return 1;
    }

    return 0;
}

int NoExcuseSR_MenuAction(int index, int action, int param) {
    ensureInit();
    const bool hasModeRow = g_hasTurboOdd && !g_isRdna4Native.load(std::memory_order_acquire);
    const int rcasIdx = hasModeRow ? 1 : 0;
    if (hasModeRow && index == 0) {
        const int optCnt = g_hasLite ? 3 : 2;
        int cur = NoExcuseSR_GetMode();
        int next = cur;
        switch (action) {
            case NE_MENU_ACT_LEFT:
                next = (cur + optCnt - 1) % optCnt;
                break;
            case NE_MENU_ACT_RIGHT:
            case NE_MENU_ACT_ENTER:
                next = (cur + 1) % optCnt;
                break;
            case NE_MENU_ACT_SELECT_OPT:
                if (param >= 0 && param < optCnt) next = param;
                break;
            case NE_MENU_ACT_DIGIT:
                if (param >= 1 && param <= optCnt) next = param - 1;
                break;
            default:
                break;
        }
        if (next != cur) {
            NoExcuseSR_SetMode(next);
            return 1;
        }
        return 0;
    }

    if (index == rcasIdx) {
        int cur = NoExcuseSR_GetSharpness();
        int next = cur;
        switch (action) {
            case NE_MENU_ACT_LEFT:
                next = sr_ov::Canvas::stepSharpness(cur, -1);
                break;
            case NE_MENU_ACT_RIGHT:
                next = sr_ov::Canvas::stepSharpness(cur, +1);
                break;
            case NE_MENU_ACT_RESET:
                next = -1;
                break;
            case NE_MENU_ACT_ENTER:
                next = (param != 0)
                    ? ((cur < 0) ? 0 : ((cur == 0) ? 30 : -1))
                    : ((cur < 0) ? 0 : -1);
                break;
            case NE_MENU_ACT_DIGIT:
                if (param == 0) next = 0;
                break;
            default:
                break;
        }
        if (next != cur) {
            NoExcuseSR_SetSharpness(next);
            return 1;
        }
        return 0;
    }

    return 0;
}

// ============================================================================
// OptiScaler Plugin SDK Integration (custom/<name>/ffx/amd_fidelityfx_upscaler_dx12.dll)
// Exposes live FSR4+ / FSR4- / FSR4- Lite + Pre-HUD RCAS controls in OptiScaler's PLUGINS sidebar.
// ============================================================================
static const OptiPluginApi* g_optiApi = nullptr;
static OptiPlugin*          g_optiPlugin = nullptr;
static int32_t              g_optiLastManualRcas = 50;

static void optiSrDrawTab(void*) {
    const OptiPluginApi* api = g_optiApi;
    OptiPlugin* plugin = g_optiPlugin;
    if (!api || !plugin) return;

    ensureInit();

    if (OPTI_API_HAS(api, Section)) api->Section("NoExcuse-SR — Super Resolution Mode");

    if (g_isRdna4Native.load(std::memory_order_acquire)) {
        if (OPTI_API_HAS(api, TextDisabled)) {
            api->TextDisabled("RDNA 4 Native FP8 active (zero shader patching; Monolithic FSR 4.1.2 upgrade & RCAS active).");
        }
    } else if (g_hasTurboOdd) {
        const char* modeItems[3] = {
            "FSR4+ (Default — Higher Fidelity)",
            "FSR4- (Half-Width 12P + AlphaGuard D)",
            "FSR4- Lite (Quarter 2x2 12P + AlphaGuard D)"
        };
        const int32_t itemCount = g_hasLite ? 3 : 2;
        int32_t curMode = NoExcuseSR_GetMode();
        if (curMode < 0 || curMode >= itemCount) curMode = 0;

        if (OPTI_API_HAS(api, Combo) && api->Combo("SR Mode##ne_sr_mode", &curMode, modeItems, itemCount, nullptr)) {
            int eff = NoExcuseSR_SetMode(curMode);
            if (OPTI_API_HAS(api, SetInt)) api->SetInt(plugin, "SrMode", eff);
        }
        if (OPTI_API_HAS(api, ItemTooltip)) {
            api->ItemTooltip("Switch live without restarting:\n- FSR4+: Full-res Hybrid FP16+INT8\n- FSR4-: Balanced high speedup, flat frametime\n- FSR4- Lite: Max flat-frametime FPS gain");
        }
    } else if (OPTI_API_HAS(api, TextDisabled)) {
        api->TextDisabled("Shader cache loaded in FSR4+ only mode (rebuild cache for FSR4- / Lite).");
    }

    if (OPTI_API_HAS(api, Section)) api->Section("Pre-HUD RCAS Sharpness");

    const int curSh  = NoExcuseSR_GetSharpness();
    const int gameSh = NoExcuseSR_GetGameSharpness();
    if (curSh > 0) g_optiLastManualRcas = curSh;

    const char* rcasModeItems[3] = { "Auto (Game Default)", "Off (Forced)", "Manual Override" };
    int32_t rcasKind = (curSh < 0) ? 0 : ((curSh == 0) ? 1 : 2);
    if (OPTI_API_HAS(api, Combo) && api->Combo("RCAS Mode##ne_sr_rcas_mode", &rcasKind, rcasModeItems, 3, nullptr)) {
        int nextSh = (rcasKind == 0) ? -1 : ((rcasKind == 1) ? 0 : g_optiLastManualRcas);
        int eff = NoExcuseSR_SetSharpness(nextSh);
        if (OPTI_API_HAS(api, SetInt)) api->SetInt(plugin, "RcasSharpness", eff);
    }

    if (rcasKind == 2) {
        int32_t sliderVal = (curSh > 0) ? curSh : g_optiLastManualRcas;
        if (sliderVal < 10) sliderVal = 10;
        if (sliderVal > 100) sliderVal = 100;
        if (OPTI_API_HAS(api, SliderInt) && api->SliderInt("Sharpness##ne_sr_rcas_val", &sliderVal, 10, 100, "%d%%")) {
            g_optiLastManualRcas = sliderVal;
            int eff = NoExcuseSR_SetSharpness(sliderVal);
            if (OPTI_API_HAS(api, SetInt)) api->SetInt(plugin, "RcasSharpness", eff);
        }
    }

    if (OPTI_API_HAS(api, TextDisabled)) {
        char stBuf[128];
        if (gameSh < 0)       snprintf(stBuf, sizeof(stBuf), "Game RCAS input: waiting for first dispatch...");
        else if (gameSh == 0) snprintf(stBuf, sizeof(stBuf), "Game RCAS input: OFF");
        else                  snprintf(stBuf, sizeof(stBuf), "Game RCAS input: %d%%", gameSh);
        api->TextDisabled(stBuf);
    }

    if (OPTI_API_HAS(api, Spacing)) api->Spacing();
    if (OPTI_API_HAS(api, Button) && api->Button("Save Settings##ne_sr_save")) {
        if (OPTI_API_HAS(api, SaveSettings)) api->SaveSettings(plugin);
    }
    if (OPTI_API_HAS(api, SameLine)) api->SameLine();
    if (OPTI_API_HAS(api, Button) && api->Button("Reset Defaults##ne_sr_reset")) {
        NoExcuseSR_SetMode(0);
        NoExcuseSR_SetSharpness(-1);
        if (OPTI_API_HAS(api, ResetValue)) {
            api->ResetValue(plugin, "SrMode");
            api->ResetValue(plugin, "RcasSharpness");
        }
    }
}

bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* plugin) {
    if (!api || !plugin || !OPTI_API_HAS(api, RegisterTab)) return false;
    g_optiApi = api;
    g_optiPlugin = plugin;
    ensureInit();

    // Suppress standalone Win32 [Home] overlay when OptiScaler hosts our tab
    sr_ov::StandaloneOverlay::instance().setExternalMenuHost(true);

    // Load persisted OptiScaler.ini [Plugin.<folder>] overrides if set
    if (OPTI_API_HAS(api, GetInt)) {
        int32_t savedMode = api->GetInt(plugin, "SrMode", -999);
        if (savedMode >= 0 && savedMode <= 2) {
            NoExcuseSR_SetMode(savedMode);
        }
        int32_t savedRcas = api->GetInt(plugin, "RcasSharpness", -999);
        if (savedRcas >= -1 && savedRcas <= 100) {
            NoExcuseSR_SetSharpness(savedRcas);
        }
    }

    bool ok = api->RegisterTab(plugin, "NoExcuse-SR", "FSR4+ / FSR4- / FSR4- Lite & Pre-HUD RCAS", &optiSrDrawTab, nullptr);
    if (ok && OPTI_API_HAS(api, Log)) {
        api->Log(plugin, OptiLog_Info, "NoExcuse-SR v2.2.5 OptiScaler plugin tab registered.");
    }
    return ok;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hSelf = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}
