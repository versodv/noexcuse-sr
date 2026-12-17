// NoExcuse-SR: RDNA 2 & RDNA 3 Proxy DLL (amd_fidelityfx_upscaler_dx12.dll)
// Drop-in wrapper around the official amd_fidelityfx_upscaler_dx12_orig.dll.
// - Forwards all 5 official FFX API exports (ffxConfigure, ffxCreateContext, ffxDestroyContext, ffxDispatch, ffxQuery)
// - Loads user-generated fsr412_rdna3_opt.bin next to this DLL (supports <=1080p Bucket A, 1440p-4K Bucket B, Model B + Model A 3x)
// - Matches stock shaders strictly by exact (FNV-1a64 stockHash, stockSize, isModelA) -> zero false positives
// - Appends AMD Shader Intrinsics UAV (u0, space2147420894) ONLY on RDNA 3 caches that require WMMA (untouched on RDNA 2!)
// - Lock-free hot path + atomic all-or-nothing rollback to stock on any mismatch or error

#include <windows.h>
#include <d3d12.h>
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
    ID3D12PipelineState* evenPso = nullptr;
    ID3D12PipelineState* oddPso  = nullptr;
    bool                 halfX   = false;
};

struct TurboPsoTable {
    static constexpr uint32_t MAX_SWAPS = 64;
    static constexpr uint32_t MAX_SKIPS = 64;
    TurboSwapPair        swaps[MAX_SWAPS] = {};
    ID3D12PipelineState* skips[MAX_SKIPS] = {};
    uint32_t             nSwaps = 0;
    uint32_t             nSkips = 0;

    void addSwap(ID3D12PipelineState* ev, ID3D12PipelineState* od, bool halfX = false) {
        for (uint32_t i = 0; i < nSwaps; ++i) {
            if (swaps[i].evenPso == ev) {
                if (od && od != swaps[i].oddPso) od->Release();
                return;
            }
        }
        if (nSwaps < MAX_SWAPS) swaps[nSwaps++] = { ev, od, halfX };
        else if (od) od->Release();
    }
    void addSkip(ID3D12PipelineState* p) {
        for (uint32_t i = 0; i < nSkips; ++i) if (skips[i] == p) return;
        if (nSkips < MAX_SKIPS) skips[nSkips++] = p;
    }
    void mergeFrom(const TurboPsoTable& src) {
        for (uint32_t i = 0; i < src.nSwaps; ++i) addSwap(src.swaps[i].evenPso, src.swaps[i].oddPso, src.swaps[i].halfX);
        for (uint32_t i = 0; i < src.nSkips; ++i) addSkip(src.skips[i]);
    }
    void releaseOwned() {
        for (uint32_t i = 0; i < nSwaps; ++i) {
            if (swaps[i].oddPso) { swaps[i].oddPso->Release(); swaps[i].oddPso = nullptr; }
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

struct ClHookEntry {
    PFN_ClDispatch origDispatch = nullptr;
    PFN_ClSetPSO   origSetPSO   = nullptr;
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

static std::mutex g_initMtx;
static bool g_initialized = false;
static bool g_needsAmdExt = false;
static bool g_hasTurboOdd = false;
static std::atomic<int>      g_srMode{0}; // 0 = Exact (default, bit-identical v2.0), 1 = Turbo (live toggleable!)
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

static std::mutex g_clHookMtx;
static std::unordered_map<void**, ClHookEntry> g_clVtableHooks;
static std::atomic<void**>         g_fastClVt{nullptr};
static std::atomic<PFN_ClDispatch> g_fastOrigClDispatch{nullptr};
static std::atomic<PFN_ClSetPSO>   g_fastOrigClSetPSO{nullptr};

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
static thread_local bool t_oddFrameActive = false;
static thread_local bool t_skipNextDispatch = false;
static thread_local bool t_halfDispatchX = false;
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

static void logMsg(const char* fmt, ...) {
    static std::mutex logMtx;
    std::lock_guard<std::mutex> lk(logMtx);
    static FILE* fp = nullptr;
    if (!fp) {
        std::wstring logPath = (g_standaloneMode ? getLocalCacheDir() : getSelfDir()) + L"fsr412_rdna3_opt.log";
        fp = _wfopen(logPath.c_str(), L"w");
        if (!fp && !g_standaloneMode) {
            logPath = getLocalCacheDir() + L"fsr412_rdna3_opt.log";
            fp = _wfopen(logPath.c_str(), L"w");
        }
    }
    if (!fp) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    va_end(ap);
    fflush(fp);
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
    for (uint32_t i = 0; i < fh.entryCount; ++i) {
        const auto& e = entries[i];
        if (e.optSize == 0 || e.optSize > 16u * 1024u * 1024u) continue;
        if (static_cast<size_t>(e.optOffset) + static_cast<size_t>(e.optSize) > len) continue;
        if (e.flags & fsr4opt::FLAG_NEEDS_AMD_EXT_UAV) g_needsAmdExt = true;
        uint32_t oddVar = (e.flags & fsr4opt::FLAG_TURBO_ODD_VARIANT) ? 1u : 0u;
        if (oddVar) g_hasTurboOdd = true;
        CachedShader cs;
        cs.bytecode.assign(data + e.optOffset, data + e.optOffset + e.optSize);
        cs.flags = e.flags;
        cs.name.assign(e.name, strnlen(e.name, sizeof(e.name)));
        uint32_t isModelA = (e.flags & fsr4opt::FLAG_MODEL_A) ? 1u : 0u;
        g_shaderCache[{ e.stockHash, e.stockSize, isModelA, oddVar }] = std::move(cs);
        ++loaded;
    }
    logMsg("[FSR4-OPT] Loaded %zu optimized shaders from %s (arch=%s, mode=%s).\n",
        loaded, sourceLabel, g_needsAmdExt ? "RDNA3(WMMA+DP4A)" : "RDNA2(DP4A)",
        g_hasTurboOdd ? "FSR4+/FSR4-(HalfWidth12P)" : "EXACT");
    return loaded > 0;
}

static void loadCacheLocked(const std::wstring& dir) {
    // 1. Prefer external fsr412_rdna3_opt.bin next to DLL if present (allows easy override)
    std::wstring binPath = dir + L"fsr412_rdna3_opt.bin";
    FILE* fp = _wfopen(binPath.c_str(), L"rb");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (sz > 0) {
            std::vector<uint8_t> buf(static_cast<size_t>(sz));
            if (fread(buf.data(), 1, buf.size(), fp) == buf.size()) {
                fclose(fp);
                parseCacheMemory(buf.data(), buf.size(), "fsr412_rdna3_opt.bin");
                return;
            }
        }
        fclose(fp);
    }

    // 2. Fallback to embedded RCDATA(101) inside single-file standalone DLL
    const uint8_t* resPtr = nullptr;
    size_t resSize = 0;
    if (getEmbeddedResource(kResIdOptBin, resPtr, resSize)) {
        parseCacheMemory(resPtr, resSize, "embedded RCDATA");
        return;
    }

    logMsg("[FSR4-OPT] No shader cache found (external or embedded); running stock passthrough.\n");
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

static bool ensureInit() {
    std::lock_guard<std::mutex> lk(g_initMtx);
    if (g_initialized) return g_hOrig != nullptr;
    g_initialized = true;

    std::wstring dir = getSelfDir();
    std::wstring origPath = dir + L"amd_fidelityfx_upscaler_dx12_orig.dll";
    if (GetFileAttributesW(origPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        g_standaloneMode = false;
        g_hOrig = LoadLibraryW(origPath.c_str());
    } else {
        g_standaloneMode = true;
        g_hOrig = loadEmbeddedOrigDll();
    }

    if (!g_hOrig) {
        logMsg("[FSR4-OPT] ERROR: Could not load original FSR 4.1.2 DLL (standalone=%d, err=%lu)\n",
            (int)g_standaloneMode, GetLastError());
        return false;
    }

    g_origConfigure      = reinterpret_cast<PFN_ffxConfigure>(GetProcAddress(g_hOrig, "ffxConfigure"));
    g_origCreateContext  = reinterpret_cast<PFN_ffxCreateContext>(GetProcAddress(g_hOrig, "ffxCreateContext"));
    g_origDestroyContext = reinterpret_cast<PFN_ffxDestroyContext>(GetProcAddress(g_hOrig, "ffxDestroyContext"));
    g_origDispatch       = reinterpret_cast<PFN_ffxDispatch>(GetProcAddress(g_hOrig, "ffxDispatch"));
    g_origQuery          = reinterpret_cast<PFN_ffxQuery>(GetProcAddress(g_hOrig, "ffxQuery"));

    loadCacheLocked(dir);

    // Load persistent SR mode from noexcuse_sr.ini next to this DLL (default: FSR4+)
    g_srIniPath = dir + L"noexcuse_sr.ini";
    if (g_hasTurboOdd) {
        wchar_t val[32] = {};
        GetPrivateProfileStringW(L"NoExcuseSR", L"Mode", L"FSR4+", val, 32, g_srIniPath.c_str());
        bool wantTurbo = (_wcsicmp(val, L"FSR4-") == 0 || _wcsicmp(val, L"Turbo") == 0 || _wcsicmp(val, L"1") == 0);
        g_srMode.store(wantTurbo ? 1 : 0, std::memory_order_release);
    } else {
        g_srMode.store(0, std::memory_order_release);
    }
    return true;
}

static void saveSrModeIni(int mode) {
    // Non-blocking background write so toggling FSR4+ / FSR4- NEVER causes a disk I/O hitch on the render thread!
    struct SaveArg { std::wstring path; int mode; };
    std::wstring p;
    {
        std::lock_guard<std::mutex> lk(g_iniMtx);
        p = g_srIniPath;
    }
    if (p.empty()) return;
    auto* arg = new SaveArg{ std::move(p), mode };
    HANDLE ht = CreateThread(nullptr, 0, [](LPVOID lp) -> DWORD {
        auto* a = static_cast<SaveArg*>(lp);
        std::lock_guard<std::mutex> lk(g_iniMtx);
        WritePrivateProfileStringW(L"NoExcuseSR", L"Mode", (a->mode == 1) ? L"FSR4-" : L"FSR4+", a->path.c_str());
        delete a;
        return 0;
    }, arg, 0, nullptr);
    if (ht) CloseHandle(ht);
    else {
        std::lock_guard<std::mutex> lk(g_iniMtx);
        WritePrivateProfileStringW(L"NoExcuseSR", L"Mode", (arg->mode == 1) ? L"FSR4-" : L"FSR4+", arg->path.c_str());
        delete arg;
    }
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
                        if (t_oddFrameActive) t_activeTurbo.addSkip(psoPtr);
                    } else {
                        ShaderKey oddKey{ key.hash, key.size, key.modelA, 1u };
                        auto oit = g_shaderCache.find(oddKey);
                        if (oit != g_shaderCache.end()) {
                            D3D12_COMPUTE_PIPELINE_STATE_DESC oddDesc = *desc;
                            oddDesc.CS.pShaderBytecode = oit->second.bytecode.data();
                            oddDesc.CS.BytecodeLength  = oit->second.bytecode.size();
                            ID3D12PipelineState* oddPso = nullptr;
                            if (SUCCEEDED(orig(d, &oddDesc, IID_PPV_ARGS(&oddPso))) && oddPso) {
                                bool halfX = (oit->second.flags & fsr4opt::FLAG_TURBO_HALF_X) != 0;
                                t_newTurbo.addSwap(psoPtr, oddPso, halfX);
                                if (t_oddFrameActive && t_activeTurbo.nSwaps < TurboPsoTable::MAX_SWAPS) {
                                    t_activeTurbo.swaps[t_activeTurbo.nSwaps++] = { psoPtr, oddPso, halfX };
                                }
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
                    if (t_oddFrameActive) t_activeTurbo.addSkip(psoPtr);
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
                if (t_oddFrameActive) t_activeTurbo.addSkip(psoPtr);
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
                        if (t_oddFrameActive) t_activeTurbo.addSkip(psoPtr);
                    } else {
                        ShaderKey oddKey{ matchedKey.hash, matchedKey.size, matchedKey.modelA, 1u };
                        auto oit = g_shaderCache.find(oddKey);
                        if (oit != g_shaderCache.end()) {
                            auto* oddBc = reinterpret_cast<D3D12_SHADER_BYTECODE*>(copy.data() + csOff);
                            oddBc->pShaderBytecode = oit->second.bytecode.data();
                            oddBc->BytecodeLength  = oit->second.bytecode.size();
                            ID3D12PipelineState* oddPso = nullptr;
                            if (SUCCEEDED(orig(d, &nd, IID_PPV_ARGS(&oddPso))) && oddPso) {
                                bool halfX = (oit->second.flags & fsr4opt::FLAG_TURBO_HALF_X) != 0;
                                t_newTurbo.addSwap(psoPtr, oddPso, halfX);
                                if (t_oddFrameActive && t_activeTurbo.nSwaps < TurboPsoTable::MAX_SWAPS) {
                                    t_activeTurbo.swaps[t_activeTurbo.nSwaps++] = { psoPtr, oddPso, halfX };
                                }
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

static void hookDevice(ID3D12Device* dev) {
    if (!dev || g_shaderCache.empty()) return;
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
    void** vt = *reinterpret_cast<void***>(clObj);
    if (vt == g_fastClVt.load(std::memory_order_acquire)) {
        return g_fastOrigClDispatch.load(std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> lk(g_clHookMtx);
    auto it = g_clVtableHooks.find(vt);
    return (it != g_clVtableHooks.end()) ? it->second.origDispatch : nullptr;
}

static inline PFN_ClSetPSO getOrigClSetPSO(void* clObj) {
    void** vt = *reinterpret_cast<void***>(clObj);
    if (vt == g_fastClVt.load(std::memory_order_acquire)) {
        return g_fastOrigClSetPSO.load(std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> lk(g_clHookMtx);
    auto it = g_clVtableHooks.find(vt);
    return (it != g_clVtableHooks.end()) ? it->second.origSetPSO : nullptr;
}

static void STDMETHODCALLTYPE hkClSetPSO(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso) {
    auto orig = getOrigClSetPSO(cl);
    if (!orig) return;
    if (!t_oddFrameActive) {
        orig(cl, pso);
        return;
    }
    for (uint32_t i = 0; i < t_activeTurbo.nSwaps; ++i) {
        if (t_activeTurbo.swaps[i].evenPso == pso) {
            t_skipNextDispatch = false;
            t_halfDispatchX = t_activeTurbo.swaps[i].halfX;
            orig(cl, t_activeTurbo.swaps[i].oddPso);
            return;
        }
    }
    for (uint32_t i = 0; i < t_activeTurbo.nSkips; ++i) {
        if (t_activeTurbo.skips[i] == pso) {
            t_skipNextDispatch = true;
            t_halfDispatchX = false;
            return;
        }
    }
    t_skipNextDispatch = false;
    t_halfDispatchX = false;
    orig(cl, pso);
}

static void STDMETHODCALLTYPE hkClDispatch(ID3D12GraphicsCommandList* cl, UINT x, UINT y, UINT z) {
    if (t_oddFrameActive) {
        if (t_skipNextDispatch) return;
        if (t_halfDispatchX) x = (x + 1u) >> 1u;
    }
    auto orig = getOrigClDispatch(cl);
    if (orig) orig(cl, x, y, z);
}

static void hookCmdList(ID3D12GraphicsCommandList* cl) {
    if (!cl || !g_hasTurboOdd) return;
    void** vt = *reinterpret_cast<void***>(cl);
    if (vt == g_fastClVt.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(g_clHookMtx);
    if (g_clVtableHooks.find(vt) != g_clVtableHooks.end()) return;

    DWORD oldP = 0;
    if (!VirtualProtect(vt, 30 * sizeof(void*), PAGE_READWRITE, &oldP)) return;
    ClHookEntry entry{};
    entry.origDispatch = reinterpret_cast<PFN_ClDispatch>(vt[14]);
    entry.origSetPSO   = reinterpret_cast<PFN_ClSetPSO>(vt[25]);
    g_clVtableHooks[vt] = entry;
    if (g_fastClVt.load(std::memory_order_relaxed) == nullptr) {
        g_fastOrigClDispatch.store(entry.origDispatch, std::memory_order_relaxed);
        g_fastOrigClSetPSO.store(entry.origSetPSO, std::memory_order_relaxed);
        g_fastClVt.store(vt, std::memory_order_release);
    }
    InterlockedExchangePointer(&vt[14], reinterpret_cast<void*>(hkClDispatch));
    InterlockedExchangePointer(&vt[25], reinterpret_cast<void*>(hkClSetPSO));
    VirtualProtect(vt, 30 * sizeof(void*), oldP, &oldP);
}

extern "C" {

int NoExcuseSR_HasTurbo();
int NoExcuseSR_GetMode();
int NoExcuseSR_SetMode(int mode);
int NoExcuseSR_IsActive();

ffxReturnCode_t ffxConfigure(ffxContext* context, const ffxConfigureDescHeader* desc) {
    if (!ensureInit() || !g_origConfigure) return 1;
    return g_origConfigure(context, desc);
}

ffxReturnCode_t ffxCreateContext(ffxContext* context, ffxCreateContextDescHeader* desc, const ffxAllocationCallbacks* memCb) {
    if (!ensureInit() || !g_origCreateContext) return 1;

    ID3D12Device* dev = nullptr;
    uint32_t maxRw = 0, maxRh = 0, maxUw = 0, maxUh = 0;
    bool isDrs = false;
    bool isHdr = false;
    for (ffxApiHeader* h = desc; h != nullptr; h = h->pNext) {
        if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12) {
            dev = reinterpret_cast<ffxCreateBackendDX12Desc*>(h)->device;
        } else if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE) {
            auto* up = reinterpret_cast<ffxCreateContextDescUpscale*>(h);
            maxRw = up->maxRenderSize.width;  maxRh = up->maxRenderSize.height;
            maxUw = up->maxUpscaleSize.width; maxUh = up->maxUpscaleSize.height;
            isDrs = (up->flags & FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION) != 0;
            isHdr = (up->flags & FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE) != 0 &&
                    (up->flags & FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE) == 0;
        }
    }
    if (dev) {
        hookDevice(dev);
        sr_ov::StandaloneOverlay::instance().bindCallbacks(NoExcuseSR_GetMode, NoExcuseSR_SetMode, NoExcuseSR_HasTurbo);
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
    t_forceStock = false;
    t_useModelA = isUltraPerfRatio(maxRw, maxRh, maxUw, maxUh);
    t_newTurbo = {};
    ffxReturnCode_t rc = g_origCreateContext(context, desc, memCb);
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
        ci.maxUpW = maxUw; ci.maxUpH = maxUh; ci.stockOnly = false; ci.isDrs = isDrs; ci.isHdr = isHdr;
        ci.turbo = createdTurbo;
        std::lock_guard<std::mutex> lk(g_ctxMtx);
        g_ctxInfo[*context] = ci;
        g_fastCtxPacked.store(packCtxInfo(ci), std::memory_order_relaxed);
        g_fastCtx.store(*context, std::memory_order_release);
    } else {
        createdTurbo.releaseOwned();
    }
    if (rc == 0 && patched > 0) {
        logMsg("[FSR4-OPT] ffxCreateContext succeeded: patched %d optimized shaders (arch=%s, model=%s, mode=%s, 0 missed).\n",
            patched, g_needsAmdExt ? "RDNA3" : "RDNA2", t_useModelA ? "A-3x" : "B",
            g_hasTurboOdd ? "TURBO" : "EXACT");
    }
    return rc;
}

ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks* memCb) {
    if (!ensureInit() || !g_origDestroyContext) return 1;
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
    if (!ensureInit() || !g_origDispatch) return 1;
    uint32_t rw = 0, rh = 0, uw = 0, uh = 0;
    bool ddReset = false;
    bool ddPq = false;
    float ddPreExp = 1.0f;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Resource* outTex = nullptr;
    for (const ffxApiHeader* h = desc; h != nullptr; h = h->pNext) {
        if (h->type == FFX_API_DISPATCH_DESC_TYPE_UPSCALE) {
            auto* dd = reinterpret_cast<const ffxDispatchDescUpscale*>(h);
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

    g_lastSrDispatchTick.store(GetTickCount64(), std::memory_order_relaxed);

    ContextInfo ci{};
    bool runOdd = false;
    const bool turboWanted = g_hasTurboOdd && (g_srMode.load(std::memory_order_acquire) == 1);
    if (!turboWanted) {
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
                // Zero-sawtooth Half-Width Full 12-Pass U-Net FSR4-: runs ALL 12 U-Net passes at W2/2 x H2 EVERY frame!
                if (!cref.stockOnly && cref.turbo.nSwaps > 0 && cref.turbo.nSkips > 0) {
                    runOdd = true;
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
    t_forceStock = ci.stockOnly;
    t_useModelA = useA;
    t_newTurbo = {};
    t_oddFrameActive = runOdd;
    t_skipNextDispatch = false;
    t_halfDispatchX = false;
    ffxReturnCode_t rc = g_origDispatch(context, desc);
    t_oddFrameActive = false;
    t_skipNextDispatch = false;
    t_halfDispatchX = false;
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
        logMsg("[FSR4-OPT] ffxDispatch lazy-init: patched %d optimized shaders (arch=%s, model=%s, mode=%s, %d missed).\n",
            patched, g_needsAmdExt ? "RDNA3" : "RDNA2", useA ? "A-3x" : "B",
            g_hasTurboOdd ? "TURBO" : "EXACT", missed);
    }
    if (rc == 0) {
        sr_ov::StandaloneOverlay::instance().onDispatchTick();
    }
    return rc;
}

ffxReturnCode_t ffxQuery(ffxContext* context, ffxQueryDescHeader* desc) {
    if (!ensureInit() || !g_origQuery) return 1;
    return g_origQuery(context, desc);
}

// Interop C API for live in-game Exact <-> Turbo toggling (used by both NoExcuse-FG unified menu & standalone SR overlay)
int NoExcuseSR_HasTurbo() {
    ensureInit();
    return g_hasTurboOdd ? 1 : 0;
}

int NoExcuseSR_GetMode() {
    ensureInit();
    return g_hasTurboOdd ? g_srMode.load(std::memory_order_acquire) : 0;
}

int NoExcuseSR_SetMode(int mode) {
    ensureInit();
    int eff = (g_hasTurboOdd && mode != 0) ? 1 : 0;
    int prev = g_srMode.exchange(eff, std::memory_order_acq_rel);
    if (prev != eff) {
        saveSrModeIni(eff);
        logMsg("[FSR4-OPT] Live mode switched to %s.\n", eff ? "FSR4- (Half-Width Full 12P U-Net)" : "FSR4+ (RDNA4 FP8)");
    }
    return eff;
}

int NoExcuseSR_IsActive() {
    uint64_t last = g_lastSrDispatchTick.load(std::memory_order_relaxed);
    return (last != 0 && (GetTickCount64() - last) < 3000ULL) ? 1 : 0;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hSelf = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}
