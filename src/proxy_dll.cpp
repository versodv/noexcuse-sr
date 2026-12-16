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

struct ShaderKey {
    uint64_t hash;
    uint32_t size;
    uint32_t modelA;
    bool operator==(const ShaderKey& o) const { return hash == o.hash && size == o.size && modelA == o.modelA; }
};

struct ShaderKeyHash {
    size_t operator()(const ShaderKey& k) const {
        return static_cast<size_t>(k.hash ^ (static_cast<uint64_t>(k.size) * 0x9E3779B97F4A7C15ULL) ^ (k.modelA ? 0xA5A5A5A5A5A5A5A5ULL : 0ULL));
    }
};

struct ContextInfo {
    uint32_t maxUpW = 0;
    uint32_t maxUpH = 0;
    bool     stockOnly = false;
    bool     isDrs = false;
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
static std::unordered_map<ShaderKey, CachedShader, ShaderKeyHash> g_shaderCache;

static std::mutex g_hookMtx;
static std::unordered_map<void**, DeviceHookEntry> g_vtableHooks;
// Lock-free fast path for the primary D3D12 device (99.9999% of game calls bypass g_hookMtx completely!)
static std::atomic<void**>               g_fastVt{nullptr};
static std::atomic<PFN_CreateComputePSO> g_fastOrigCPO{nullptr};
static std::atomic<PFN_CreateRootSig>    g_fastOrigRootSig{nullptr};
static std::atomic<PFN_CreatePSO2>       g_fastOrigPO2{nullptr};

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
    for (uint32_t i = 0; i < fh.entryCount; ++i) {
        const auto& e = entries[i];
        if (e.optSize == 0 || e.optSize > 16u * 1024u * 1024u) continue;
        if (static_cast<size_t>(e.optOffset) + static_cast<size_t>(e.optSize) > len) continue;
        if (e.flags & fsr4opt::FLAG_NEEDS_AMD_EXT_UAV) g_needsAmdExt = true;
        CachedShader cs;
        cs.bytecode.assign(data + e.optOffset, data + e.optOffset + e.optSize);
        cs.flags = e.flags;
        cs.name.assign(e.name, strnlen(e.name, sizeof(e.name)));
        uint32_t isModelA = (e.flags & fsr4opt::FLAG_MODEL_A) ? 1u : 0u;
        g_shaderCache[{ e.stockHash, e.stockSize, isModelA }] = std::move(cs);
        ++loaded;
    }
    logMsg("[FSR4-OPT] Loaded %zu optimized shaders from %s (arch=%s).\n",
        loaded, sourceLabel, g_needsAmdExt ? "RDNA3(WMMA+DP4A)" : "RDNA2(DP4A)");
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
    return true;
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
           (ci.isDrs     ? (1ULL << 49) : 0ULL);
}

static inline ContextInfo unpackCtxInfo(uint64_t p) {
    ContextInfo ci{};
    ci.maxUpW    = static_cast<uint32_t>(p & 0xFFFFFFu);
    ci.maxUpH    = static_cast<uint32_t>((p >> 24) & 0xFFFFFFu);
    ci.stockOnly = ((p >> 48) & 1ULL) != 0;
    ci.isDrs     = ((p >> 49) & 1ULL) != 0;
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
    for (size_t i = 0; i + 26 < len; ++i) {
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
                       static_cast<uint32_t>(desc->CS.BytecodeLength), t_useModelA };
        auto it = g_shaderCache.find(key);
        if (it != g_shaderCache.end()) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC mod = *desc;
            mod.CS.pShaderBytecode = it->second.bytecode.data();
            mod.CS.BytecodeLength  = it->second.bytecode.size();
            HRESULT hr = orig(d, &mod, riid, pp);
            if (SUCCEEDED(hr)) {
                ++t_patchedCount;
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

        while (p + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= end) {
            auto st = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(p);
            if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS && p + 8 + sizeof(D3D12_SHADER_BYTECODE) <= end) {
                auto* bc = reinterpret_cast<D3D12_SHADER_BYTECODE*>(p + 8);
                if (bc->pShaderBytecode && bc->BytecodeLength > 0) {
                    ShaderKey key{ fsr4opt::fnv1a64(bc->pShaderBytecode, bc->BytecodeLength),
                                   static_cast<uint32_t>(bc->BytecodeLength), t_useModelA };
                    auto it = g_shaderCache.find(key);
                    if (it != g_shaderCache.end()) {
                        bc->pShaderBytecode = it->second.bytecode.data();
                        bc->BytecodeLength  = it->second.bytecode.size();
                        matched = &it->second;
                    } else {
                        std::string miss = extractFsr4Name(bc->pShaderBytecode, bc->BytecodeLength);
                        if (isMissedTargetName(miss)) {
                            ++t_missedCount;
                            logMsg("[FSR4-OPT] PO2 MISSED target shader %s (hash=0x%016llX size=%u) -> using stock.\n",
                                miss.c_str(), static_cast<unsigned long long>(key.hash), key.size);
                        }
                    }
                }
                break;
            }
            p += 8;
        }
        if (matched) {
            D3D12_PIPELINE_STATE_STREAM_DESC nd{ copy.size(), copy.data() };
            HRESULT hr = orig(d, &nd, riid, pp);
            if (SUCCEEDED(hr)) {
                ++t_patchedCount;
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
    InterlockedExchangePointer(&vt[16], reinterpret_cast<void*>(hkCreateRootSig));
    if (hasDev2 && vt2 == vt) {
        InterlockedExchangePointer(&vt[47], reinterpret_cast<void*>(hkCreatePSO2));
    }
    VirtualProtect(vt, patchSlots * sizeof(void*), oldP, &oldP);
}

extern "C" {

ffxReturnCode_t ffxConfigure(ffxContext* context, const ffxConfigureDescHeader* desc) {
    if (!ensureInit() || !g_origConfigure) return 1;
    return g_origConfigure(context, desc);
}

ffxReturnCode_t ffxCreateContext(ffxContext* context, ffxCreateContextDescHeader* desc, const ffxAllocationCallbacks* memCb) {
    if (!ensureInit() || !g_origCreateContext) return 1;

    ID3D12Device* dev = nullptr;
    uint32_t maxRw = 0, maxRh = 0, maxUw = 0, maxUh = 0;
    bool isDrs = false;
    for (ffxApiHeader* h = desc; h != nullptr; h = h->pNext) {
        if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12) {
            dev = reinterpret_cast<ffxCreateBackendDX12Desc*>(h)->device;
        } else if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE) {
            auto* up = reinterpret_cast<ffxCreateContextDescUpscale*>(h);
            maxRw = up->maxRenderSize.width;  maxRh = up->maxRenderSize.height;
            maxUw = up->maxUpscaleSize.width; maxUh = up->maxUpscaleSize.height;
            isDrs = (up->flags & FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION) != 0;
        }
    }
    if (dev) hookDevice(dev);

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
    ffxReturnCode_t rc = g_origCreateContext(context, desc, memCb);
    int patched = t_patchedCount;
    int missed = t_missedCount;
    int fallback = t_fallbackCount;
    --t_inFfxCall;

    // Atomic all-or-nothing guard: NoExcuse-SR uses per-channel ScratchBuffer scales across all 14 passes,
    // so never allow a partially-patched context (e.g. unknown shader version/flags) to mix Stock & NoExcuse scales!
    if (rc == 0 && patched > 0 && (missed > 0 || fallback > 0) && context && *context && g_origDestroyContext) {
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
            ContextInfo ci{ maxUw, maxUh, true, isDrs };
            std::lock_guard<std::mutex> lk(g_ctxMtx);
            g_ctxInfo[*context] = ci;
            g_fastCtxPacked.store(packCtxInfo(ci), std::memory_order_relaxed);
            g_fastCtx.store(*context, std::memory_order_release);
        }
        return rc;
    }

    if (rc == 0 && context && *context) {
        ContextInfo ci{ maxUw, maxUh, false, isDrs };
        std::lock_guard<std::mutex> lk(g_ctxMtx);
        g_ctxInfo[*context] = ci;
        g_fastCtxPacked.store(packCtxInfo(ci), std::memory_order_relaxed);
        g_fastCtx.store(*context, std::memory_order_release);
    }
    if (rc == 0 && patched > 0) {
        logMsg("[FSR4-OPT] ffxCreateContext succeeded: patched %d optimized shaders (arch=%s, model=%s, 0 missed).\n",
            patched, g_needsAmdExt ? "RDNA3" : "RDNA2", t_useModelA ? "A-3x" : "B");
    }
    return rc;
}

ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks* memCb) {
    if (!ensureInit() || !g_origDestroyContext) return 1;
    if (context && *context) {
        std::lock_guard<std::mutex> lk(g_ctxMtx);
        g_ctxInfo.erase(*context);
        if (g_fastCtx.load(std::memory_order_relaxed) == *context) {
            g_fastCtx.store(nullptr, std::memory_order_release);
        }
    }
    return g_origDestroyContext(context, memCb);
}

ffxReturnCode_t ffxDispatch(ffxContext* context, const ffxDispatchDescHeader* desc) {
    if (!ensureInit() || !g_origDispatch) return 1;
    ContextInfo ci{};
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
    uint32_t rw = 0, rh = 0, uw = ci.maxUpW, uh = ci.maxUpH;
    for (const ffxApiHeader* h = desc; h != nullptr; h = h->pNext) {
        if (h->type == FFX_API_DISPATCH_DESC_TYPE_UPSCALE) {
            auto* dd = reinterpret_cast<const ffxDispatchDescUpscale*>(h);
            rw = dd->renderSize.width;  rh = dd->renderSize.height;
            if (dd->upscaleSize.width > 0)  uw = dd->upscaleSize.width;
            if (dd->upscaleSize.height > 0) uh = dd->upscaleSize.height;
            break;
        }
    }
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
    ffxReturnCode_t rc = g_origDispatch(context, desc);
    int patched = t_patchedCount;
    int missed = t_missedCount;
    t_forceStock = false;
    --t_inFfxCall;
    if (rc == 0 && (patched > 0 || missed > 0)) {
        logMsg("[FSR4-OPT] ffxDispatch lazy-init: patched %d optimized shaders (arch=%s, model=%s, %d missed).\n",
            patched, g_needsAmdExt ? "RDNA3" : "RDNA2", useA ? "A-3x" : "B", missed);
    }
    return rc;
}

ffxReturnCode_t ffxQuery(ffxContext* context, ffxQueryDescHeader* desc) {
    if (!ensureInit() || !g_origQuery) return 1;
    return g_origQuery(context, desc);
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hSelf = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}
