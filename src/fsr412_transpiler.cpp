// NoExcuse-SR: RDNA 4 FP8-Derived RDNA 2 & RDNA 3 INT8 Dual-Bucket Transpiler
// Reads the RDNA 4 FP8 E4M3FN models locally from the user's official amd_fidelityfx_upscaler_dx12.dll,
// calibrates per-channel symmetric + ReLU-256 + Q3 MSE scales, auto-detects RDNA 2 vs RDNA 3,
// generates all 14 optimized shaders (Bucket A <=1080p + Bucket B 1440p-4K, all flags + Ultra Performance),
// compiles them via dxc.exe, and packs into fsr412_rdna3_opt.bin indexed by exact (FNV-1a64, size, modelA).
// Zero AMD weights or proprietary DXIL blobs are stored in this source code.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <fstream>
#include <filesystem>

#include "ffx_api.h"
#include "ffx_api_types.h"
#include "ffx_api_dx12.h"
#include "ffx_upscale.h"

#include <chrono>
#include "cache_format.h"
#include "noexcuse_fp8_gen.h"
#include "apu_compat.h"

namespace fs = std::filesystem;

typedef ffxReturnCode_t (*PFN_ffxCreateContext)(ffxContext*, ffxApiHeader*, const void*);
typedef ffxReturnCode_t (*PFN_ffxDestroyContext)(ffxContext*, const void*);
typedef ffxReturnCode_t (*PFN_ffxDispatch)(ffxContext*, const ffxApiHeader*);

struct CapturedShader {
    std::string name;
    bool is1080p = false;
    bool isModelA = false;
    uint32_t createFlags = 0;
    uint32_t dispatchFlags = 0;
    uint64_t stockHash = 0;
    std::vector<uint8_t> stockBytes;
};

static bool g_curIs1080p = false;
static bool g_curIsModelA = false;
static uint32_t g_curCreateFlags = 0;
static uint32_t g_curDispatchFlags = 0;
static std::vector<CapturedShader> g_captured;
static std::unordered_set<uint64_t> g_seenKey;
static size_t g_seenTotalShaders = 0;
static size_t g_seenFsr3Fallback = 0;

static HRESULT (STDMETHODCALLTYPE *g_origCreateComputePSO)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**) = nullptr;
static HRESULT (STDMETHODCALLTYPE *g_origCheckFeatureSupport)(ID3D12Device*, D3D12_FEATURE, void*, UINT) = nullptr;
static HRESULT (STDMETHODCALLTYPE *g_origCreatePSO2)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**) = nullptr;

static std::string g_dxcPathForDummy;
static std::vector<uint8_t> g_dummyCs60;
static bool g_dummyCs60Tried = false;
static ID3D12RootSignature* g_emptyRootSig = nullptr;
static size_t g_dummyPsoCount = 0;
static bool g_win10SmLogged = false;
static bool g_simWin10 = false;

static bool runProcess(const std::string& exe, const std::string& args, const std::string& stdoutFile = "");
static bool readFileBytes(const std::string& path, std::vector<uint8_t>& out);

static bool ensureDummyCs60() {
    if (g_dummyCs60Tried) return !g_dummyCs60.empty();
    g_dummyCs60Tried = true;
    fs::path tmpBase = fs::temp_directory_path() / ("noexcuse_dummy_cs60_" + std::to_string(GetCurrentProcessId()));
    std::string hlslPath = tmpBase.string() + ".hlsl";
    std::string csoPath  = tmpBase.string() + ".cso";
    {
        std::ofstream f(hlslPath, std::ios::binary);
        if (!f) return false;
        f << "[numthreads(1,1,1)] void main() {}\n";
    }
    bool ok = runProcess(g_dxcPathForDummy, "-T cs_6_0 -E main \"" + hlslPath + "\" -Fo \"" + csoPath + "\"")
           && readFileBytes(csoPath, g_dummyCs60);
    std::error_code ec;
    fs::remove(hlslPath, ec);
    fs::remove(csoPath, ec);
    return ok && !g_dummyCs60.empty();
}

static HRESULT createDummyComputePSO(ID3D12Device* d, ID3D12RootSignature* rootSig, REFIID r, void** pp) {
    if (!d || !pp || !g_origCreateComputePSO) return E_FAIL;
    if (!ensureDummyCs60()) return E_FAIL;
    D3D12_COMPUTE_PIPELINE_STATE_DESC dummy{};
    dummy.pRootSignature = rootSig;
    dummy.CS = { g_dummyCs60.data(), g_dummyCs60.size() };
    HRESULT hr = g_origCreateComputePSO(d, &dummy, r, pp);
    if (SUCCEEDED(hr)) {
        ++g_dummyPsoCount;
        return hr;
    }
    if (!g_emptyRootSig) {
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        ID3DBlob* sigBlob = nullptr;
        ID3DBlob* errBlob = nullptr;
        if (SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)) && sigBlob) {
            d->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&g_emptyRootSig));
        }
        if (sigBlob) sigBlob->Release();
        if (errBlob) errBlob->Release();
    }
    if (g_emptyRootSig) {
        dummy.pRootSignature = g_emptyRootSig;
        hr = g_origCreateComputePSO(d, &dummy, r, pp);
        if (SUCCEEDED(hr)) ++g_dummyPsoCount;
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hkCheckFeatureSupport(
    ID3D12Device* d, D3D12_FEATURE feature, void* pFeatureSupportData, UINT featureSupportDataSize) {
    HRESULT hr = g_origCheckFeatureSupport(d, feature, pFeatureSupportData, featureSupportDataSize);
    if (feature == D3D12_FEATURE_SHADER_MODEL && pFeatureSupportData &&
        featureSupportDataSize >= sizeof(D3D12_FEATURE_DATA_SHADER_MODEL)) {
        auto* sm = reinterpret_cast<D3D12_FEATURE_DATA_SHADER_MODEL*>(pFeatureSupportData);
        constexpr D3D_SHADER_MODEL kSm66 = static_cast<D3D_SHADER_MODEL>(0x66);
        if (g_simWin10 || FAILED(hr) || sm->HighestShaderModel < kSm66) {
            if (!g_win10SmLogged) {
                g_win10SmLogged = true;
                printf("  [WIN10-COMPAT] Inbox D3D12 reported SM=0x%X (hr=0x%08lX) < SM 6.6 -> enabling offline SM 6.6 capture shim%s\n",
                    (unsigned)sm->HighestShaderModel, (unsigned long)hr, g_simWin10 ? " [SIMULATED]" : "");
            }
            sm->HighestShaderModel = kSm66;
            return S_OK;
        }
    }
    return hr;
}

static bool isTargetPass(const std::string& nm) {
    static const char* kTargets[] = {
        "fsr4_model_v07_fp8_no_scale_prepass",
        "fsr4_model_v07_fp8_no_scale_pass1",
        "fsr4_model_v07_fp8_no_scale_pass2",
        "fsr4_model_v07_fp8_no_scale_pass3",
        "fsr4_model_v07_fp8_no_scale_pass4",
        "fsr4_model_v07_fp8_no_scale_pass5",
        "fsr4_model_v07_fp8_no_scale_pass6",
        "fsr4_model_v07_fp8_no_scale_pass7",
        "fsr4_model_v07_fp8_no_scale_pass8",
        "fsr4_model_v07_fp8_no_scale_pass9",
        "fsr4_model_v07_fp8_no_scale_pass10",
        "fsr4_model_v07_fp8_no_scale_pass11",
        "fsr4_model_v07_fp8_no_scale_pass12",
        "fsr4_model_v07_fp8_no_scale_postpass",
    };
    for (const char* t : kTargets) {
        if (nm == t) return true;
    }
    return false;
}

static std::string extractEntryName(const void* bc, size_t len) {
    const char* p = static_cast<const char*>(bc);
    for (size_t i = 0; i + 6 < len; ++i) {
        if (memcmp(p + i, "fsr4_", 5) == 0) {
            size_t e = i;
            while (e < len && p[e] >= 33 && p[e] < 127 && e - i < 96) ++e;
            return std::string(p + i, e - i);
        }
    }
    return "";
}

static void recordBytecode(const void* bc, size_t len) {
    if (!bc || len < 32) return;
    ++g_seenTotalShaders;
    std::string nm = extractEntryName(bc, len);
    if (!isTargetPass(nm)) {
        const char* p = static_cast<const char*>(bc);
        for (size_t i = 0; i + 14 <= len; ++i) {
            if (memcmp(p + i, "cbFSR3Upscaler", 14) == 0) {
                ++g_seenFsr3Fallback;
                break;
            }
        }
        return;
    }
    uint64_t h = fsr4opt::fnv1a64(bc, len);
    uint64_t dedup = h ^ ((uint64_t)len * 0x9E3779B97F4A7C15ULL) ^ (g_curIsModelA ? 0xA5A5A5A5A5A5A5A5ULL : 0ULL);
    if (!g_seenKey.insert(dedup).second) return;

    CapturedShader cs;
    cs.name = nm;
    cs.is1080p = g_curIs1080p;
    cs.isModelA = g_curIsModelA;
    cs.createFlags = g_curCreateFlags;
    cs.dispatchFlags = g_curDispatchFlags;
    cs.stockHash = h;
    cs.stockBytes.assign(static_cast<const uint8_t*>(bc), static_cast<const uint8_t*>(bc) + len);
    g_captured.push_back(std::move(cs));
}

static HRESULT STDMETHODCALLTYPE hkCPO(ID3D12Device* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID r, void** pp) {
    if (desc && desc->CS.pShaderBytecode) recordBytecode(desc->CS.pShaderBytecode, desc->CS.BytecodeLength);
    HRESULT hr = g_simWin10 ? E_INVALIDARG : g_origCreateComputePSO(d, desc, r, pp);
    if (FAILED(hr) && desc && pp) {
        HRESULT dhr = createDummyComputePSO(d, desc->pRootSignature, r, pp);
        if (SUCCEEDED(dhr)) return dhr;
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hkPO2(ID3D12Device2* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID r, void** pp) {
    ID3D12RootSignature* rootSig = nullptr;
    if (desc && desc->pPipelineStateSubobjectStream && desc->SizeInBytes >= 24) {
        const uint8_t* p = static_cast<const uint8_t*>(desc->pPipelineStateSubobjectStream);
        const uint8_t* end = p + desc->SizeInBytes;
        bool foundCs = false;
        while (p + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= end) {
            auto st = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(p);
            if (!foundCs && st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS && p + 8 + sizeof(D3D12_SHADER_BYTECODE) <= end) {
                const auto* bc = reinterpret_cast<const D3D12_SHADER_BYTECODE*>(p + 8);
                recordBytecode(bc->pShaderBytecode, bc->BytecodeLength);
                foundCs = true;
            } else if (!rootSig && st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE && p + 8 + sizeof(ID3D12RootSignature*) <= end) {
                rootSig = *reinterpret_cast<ID3D12RootSignature* const*>(p + 8);
            }
            if (foundCs && rootSig) break;
            p += 8;
        }
    }
    HRESULT hr = g_simWin10 ? E_INVALIDARG : g_origCreatePSO2(d, desc, r, pp);
    if (FAILED(hr) && desc && pp) {
        HRESULT dhr = createDummyComputePSO(d, rootSig, r, pp);
        if (SUCCEEDED(dhr)) return dhr;
    }
    return hr;
}

static bool runProcess(const std::string& exe, const std::string& args, const std::string& stdoutFile) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hOut = INVALID_HANDLE_VALUE;
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    if (!stdoutFile.empty()) {
        hOut = CreateFileA(stdoutFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hOut == INVALID_HANDLE_VALUE) return false;
        si.dwFlags |= STARTF_USESTDHANDLES;
        si.hStdOutput = hOut;
        si.hStdError  = GetStdHandle(STD_ERROR_HANDLE);
        si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
    }

    std::string cmd = "\"" + exe + "\" " + args;
    std::vector<char> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back('\0');

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessA(nullptr, cmdBuf.data(), nullptr, nullptr, !stdoutFile.empty(), 0, nullptr, nullptr, &si, &pi);
    if (hOut != INVALID_HANDLE_VALUE) CloseHandle(hOut);
    if (!ok) {
        fprintf(stderr, "Failed to launch: %s (err=%lu)\n", cmd.c_str(), GetLastError());
        return false;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return exitCode == 0;
}

struct DxcJob {
    std::string args;
    bool ok = false;
};
struct DxcPool {
    std::string exe;
    DxcJob* jobs = nullptr;
    int count = 0;
    LONG nextIdx = 0;
};
static DWORD WINAPI dxcWorkerProc(LPVOID param) {
    auto* pool = reinterpret_cast<DxcPool*>(param);
    while (true) {
        LONG idx = InterlockedIncrement(&pool->nextIdx) - 1;
        if (idx >= pool->count) break;
        pool->jobs[idx].ok = runProcess(pool->exe, pool->jobs[idx].args);
    }
    return 0;
}
static bool runDxcBatch(const std::string& dxcExe, std::vector<DxcJob>& jobs) {
    if (jobs.empty()) return true;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    int nThreads = (int)si.dwNumberOfProcessors;
    if (nThreads > 12) nThreads = 12;
    if (nThreads > (int)jobs.size()) nThreads = (int)jobs.size();
    if (nThreads < 1) nThreads = 1;
    DxcPool pool{ dxcExe, jobs.data(), (int)jobs.size(), 0 };
    std::vector<HANDLE> th(nThreads);
    for (int i = 0; i < nThreads; ++i) th[i] = CreateThread(nullptr, 0, dxcWorkerProc, &pool, 0, nullptr);
    WaitForMultipleObjects(nThreads, th.data(), TRUE, INFINITE);
    for (HANDLE h : th) CloseHandle(h);
    bool allOk = true;
    for (const auto& j : jobs) if (!j.ok) allOk = false;
    return allOk;
}

static bool readFileBytes(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return !out.empty();
}

static bool writeFileBytes(const std::string& path, const std::vector<uint8_t>& data) {
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(data.data()), data.size());
    return (bool)f;
}

static std::string findDxc(const fs::path& exeDir, const std::string& cliDxc) {
    if (!cliDxc.empty() && fs::exists(cliDxc)) return cliDxc;
    std::vector<fs::path> cands = {
        exeDir / "dxc.exe",
        exeDir / "dxc" / "bin" / "x64" / "dxc.exe",
        exeDir.parent_path() / "toolchain" / "dxc" / "bin" / "x64" / "dxc.exe",
        exeDir.parent_path().parent_path() / "toolchain" / "dxc" / "bin" / "x64" / "dxc.exe",
    };
    for (auto& p : cands) {
        if (fs::exists(p)) return p.string();
    }
    return "dxc.exe";
}

static bool isRdna2DeviceId(UINT id) {
    // Navi 21 (RX 6800/6900/6950), Navi 22 (RX 6700/6750), Navi 23 (RX 6600/6650), Navi 24 (RX 6400/6500)
    if (id >= 0x73A0u && id <= 0x73FFu) return true;
    // RDNA 2 iGPUs: Rembrandt (680M/660M), Raphael (Ryzen 7000 iGPU), Van Gogh (Steam Deck), Mendocino, Dragon Range
    if (id == 0x164Du || id == 0x1681u || id == 0x163Fu || id == 0x1435u || id == 0x1506u || id == 0x164Eu) return true;
    return false;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) {
        printf("NoExcuse-SR: RDNA 4 FP8-Derived RDNA 2 & RDNA 3 Transpiler (Dual-Bucket: <=1080p & 1440p-4K)\n");
        printf("Usage: %s <official_amd_fidelityfx_upscaler_dx12.dll> [out.bin] [--dxc <dxc.exe>] [--shaders <dir>] [--rdna2] [--turbo]\n", argv[0]);
        return 1;
    }

    char selfBuf[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, selfBuf, MAX_PATH);
    fs::path exeDir = fs::path(selfBuf).parent_path();

    std::string dllPath = argv[1];
    std::string outBin  = (exeDir / "fsr412_rdna3_opt.bin").string();
    std::string cliDxc;
    fs::path shadersDir = exeDir / "shaders";
    bool forceRdna2 = false;
    bool turboMode = false;

    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--dxc") == 0 && i + 1 < argc) {
            cliDxc = argv[++i];
        } else if (strcmp(argv[i], "--shaders") == 0 && i + 1 < argc) {
            shadersDir = argv[++i];
        } else if (strcmp(argv[i], "--rdna2") == 0) {
            forceRdna2 = true;
        } else if (strcmp(argv[i], "--turbo") == 0) {
            turboMode = true;
        } else if (strcmp(argv[i], "--sim-win10") == 0) {
            g_simWin10 = true;
        } else if (argv[i][0] != '-') {
            outBin = argv[i];
        }
    }

    std::string dxcPath = findDxc(exeDir, cliDxc);
    g_dxcPathForDummy = dxcPath;
    printf("=== NoExcuse-SR: RDNA 4 FP8-Derived RDNA 2/3 INT8 Dual-Bucket Transpiler ===\n");
    printf("  Official DLL : %s\n", dllPath.c_str());
    printf("  Shaders Dir  : %s\n", shadersDir.string().c_str());
    printf("  DXC Path     : %s\n", dxcPath.c_str());
    printf("  Output Cache : %s\n\n", outBin.c_str());

    HMODULE hm = LoadLibraryA(dllPath.c_str());
    if (!hm) {
        fprintf(stderr, "ERROR: Failed to load %s (err=%lu)\n", dllPath.c_str(), GetLastError());
        return 1;
    }
    noexcuse_apu::installCoreApuCompat(hm, [](uint16_t devId, uint32_t origFam, uint32_t origRev) {
        printf("  [APU-COMPAT] Remapped AMD APU (DeviceId=0x%04X, family=0x%X, rev=0x%X) -> Navi 2x (0x8F/0x28) for full 14-pass FSR 4.1.2 INT8\n",
            (unsigned)devId, (unsigned)origFam, (unsigned)origRev);
    }, forceRdna2);
    auto pCreate   = reinterpret_cast<PFN_ffxCreateContext>(GetProcAddress(hm, "ffxCreateContext"));
    auto pDestroy  = reinterpret_cast<PFN_ffxDestroyContext>(GetProcAddress(hm, "ffxDestroyContext"));
    auto pDispatch = reinterpret_cast<PFN_ffxDispatch>(GetProcAddress(hm, "ffxDispatch"));
    if (!pCreate || !pDestroy || !pDispatch) {
        fprintf(stderr, "ERROR: DLL does not export ffxCreateContext/ffxDestroyContext/ffxDispatch\n");
        return 1;
    }

    IDXGIFactory6* fac = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) {
        fprintf(stderr, "ERROR: CreateDXGIFactory1 failed\n");
        return 1;
    }
    IDXGIAdapter1* adp = nullptr;
    UINT adapterDeviceId = 0;
    for (UINT i = 0; fac->EnumAdapters1(i, &adp) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 ad{};
        adp->GetDesc1(&ad);
        if (ad.VendorId == 0x1002) {
            adapterDeviceId = ad.DeviceId;
            printf("  AMD Adapter  : %ls (DeviceId=0x%04X)\n", ad.Description, adapterDeviceId);
            break;
        }
        adp->Release();
        adp = nullptr;
    }
    if (!adp) {
        fprintf(stderr, "ERROR: No AMD GPU adapter found.\n");
        return 1;
    }
    if (adapterDeviceId >= 0x7550u && adapterDeviceId <= 0x759Fu) {
        printf("\n[RDNA 4 NATIVE] AMD RDNA 4 GPU detected (DeviceId=0x%04X).\n", adapterDeviceId);
        printf("  RDNA 4 runs native hardware FP8 WMMA directly from official fsr412_core.dll!\n");
        printf("  Skipping RDNA 2/3 INT8 shader cache generation (not needed and incompatible with RDNA 4 FP8 dispatch layout).\n");
        adp->Release();
        fac->Release();
        FreeLibrary(hm);
        return 0;
    }
    bool useRdna2 = forceRdna2 || isRdna2DeviceId(adapterDeviceId);

    ID3D12Device* dev = nullptr;
    if (FAILED(D3D12CreateDevice(adp, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)))) {
        fprintf(stderr, "ERROR: D3D12CreateDevice failed\n");
        return 1;
    }

    void** devVt = *reinterpret_cast<void***>(dev);
    DWORD oldP = 0;
    VirtualProtect(devVt, 64 * sizeof(void*), PAGE_READWRITE, &oldP);
    g_origCreateComputePSO    = reinterpret_cast<decltype(g_origCreateComputePSO)>(devVt[11]);
    g_origCheckFeatureSupport = reinterpret_cast<decltype(g_origCheckFeatureSupport)>(devVt[13]);
    g_origCreatePSO2          = reinterpret_cast<decltype(g_origCreatePSO2)>(devVt[47]);
    InterlockedExchangePointer(&devVt[11], reinterpret_cast<void*>(hkCPO));
    InterlockedExchangePointer(&devVt[13], reinterpret_cast<void*>(hkCheckFeatureSupport));
    InterlockedExchangePointer(&devVt[47], reinterpret_cast<void*>(hkPO2));

    auto mkTex = [&](UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st) -> ID3D12Resource* {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = fmt; rd.SampleDesc.Count = 1; rd.Flags = fl;
        ID3D12Resource* r = nullptr;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    auto mkRes = [](ID3D12Resource* r, uint32_t fmt, uint32_t st) -> FfxApiResource {
        FfxApiResource res{}; res.resource = r;
        D3D12_RESOURCE_DESC d = r->GetDesc();
        res.description = { FFX_API_RESOURCE_TYPE_TEXTURE2D, fmt, (uint32_t)d.Width, d.Height, 1, 1, 0,
            (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ? FFX_API_RESOURCE_USAGE_UAV : FFX_API_RESOURCE_USAGE_READ_ONLY };
        res.state = st;
        return res;
    };

    auto captureBucket = [&](const char* label, bool is1080p, bool isModelA, UINT rw, UINT rh, UINT dw, UINT dh) -> bool {
        g_curIs1080p = is1080p;
        g_curIsModelA = isModelA;
        size_t before = g_captured.size();

        ID3D12Resource* c     = mkTex(rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ID3D12Resource* d     = mkTex(rw, rh, DXGI_FORMAT_R32_FLOAT,          D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ID3D12Resource* m     = mkTex(rw, rh, DXGI_FORMAT_R16G16_FLOAT,       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ID3D12Resource* mFull = mkTex(dw, dh, DXGI_FORMAT_R16G16_FLOAT,       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ID3D12Resource* expT  = mkTex(1,  1,  DXGI_FORMAT_R32_FLOAT,          D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ID3D12Resource* o     = mkTex(dw, dh, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        const uint32_t expModes[4] = {
            FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE,
            FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE,
            FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE,
            FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE
        };
        const uint32_t mvModes[4] = {
            0u,
            FFX_UPSCALE_ENABLE_DEPTH_INVERTED,
            FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS,
            FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS
        };
        const uint32_t jitModes[2] = {
            0u,
            FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION
        };
        const uint32_t dispColorModes[3] = {
            0u,
            FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB,
            FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_PQ
        };

        for (uint32_t em : expModes) {
            for (uint32_t mm : mvModes) {
                for (uint32_t jm : jitModes) {
                    const uint32_t fl = em | mm | jm;
                    // For sRGB/PQ dispatch flags, AMD only uses them when NON_LINEAR_COLORSPACE is NOT set (test once on HDR|AE)
                    const uint32_t maxDcm = (em == (FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE)) ? 3u : 1u;
                    for (uint32_t di = 0; di < maxDcm; ++di) {
                        const uint32_t df = dispColorModes[di];
                        g_curCreateFlags = fl;
                        g_curDispatchFlags = df;
                        ffxCreateBackendDX12Desc bk = { { FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12, nullptr }, dev };
                        ffxCreateContextDescUpscale up = {
                            { FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &bk.header },
                            fl, { rw, rh }, { dw, dh }, nullptr
                        };
                        ffxContext ctx = nullptr;
                        ffxReturnCode_t rc = pCreate(&ctx, &up.header, nullptr);
                        if (rc != 0) {
                            fprintf(stderr, "ERROR: ffxCreateContext failed for %s flags=0x%X (rc=%u)\n", label, fl, rc);
                            continue;
                        }
                        ID3D12CommandAllocator* ca = nullptr;
                        ID3D12GraphicsCommandList* cl = nullptr;
                        dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca));
                        dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl));

                        ffxDispatchDescUpscale dd{};
                        dd.header = { FFX_API_DISPATCH_DESC_TYPE_UPSCALE, nullptr };
                        dd.commandList = cl;
                        dd.color = mkRes(c, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
                        dd.depth = mkRes(d, FFX_API_SURFACE_FORMAT_R32_FLOAT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
                        dd.motionVectors = mkRes((fl & FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS) ? mFull : m,
                                                 FFX_API_SURFACE_FORMAT_R16G16_FLOAT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
                        if (!(fl & FFX_UPSCALE_ENABLE_AUTO_EXPOSURE)) {
                            dd.exposure = mkRes(expT, FFX_API_SURFACE_FORMAT_R32_FLOAT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
                        }
                        dd.output = mkRes(o, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
                        dd.motionVectorScale = { 1.0f, 1.0f };
                        dd.renderSize = { rw, rh };
                        dd.upscaleSize = { dw, dh };
                        dd.frameTimeDelta = 16.6f;
                        dd.preExposure = 1.0f;
                        dd.reset = true;
                        dd.flags = df;
                        dd.cameraNear = 0.1f;
                        dd.cameraFar = 1000.0f;
                        dd.cameraFovAngleVertical = 1.0f;
                        pDispatch(&ctx, &dd.header);
                        cl->Close();
                        if (cl) cl->Release();
                        if (ca) ca->Release();
                        pDestroy(&ctx, nullptr);
                    }
                }
            }
        }

        if (c)     c->Release();
        if (d)     d->Release();
        if (m)     m->Release();
        if (mFull) mFull->Release();
        if (expT)  expT->Release();
        if (o)     o->Release();
        printf("  Captured %-22s: %zu unique target shader permutations\n", label, g_captured.size() - before);
        if (g_captured.size() == before) {
            fprintf(stderr, "  DIAG: Saw %zu total shaders (%zu FSR3 fallback) with 0 matching FSR 4.1.2 INT8 passes.\n",
                g_seenTotalShaders, g_seenFsr3Fallback);
        }
        return (g_captured.size() > before);
    };

    if (!captureBucket("Bucket A (<=1080p B)", true,  false, 1280, 720, 1920, 1080)) return 1;
    if (!captureBucket("Bucket A (UP 3x A)",   true,  true,   640, 360, 1920, 1080)) return 1;
    if (!captureBucket("Bucket B (1440p-4K B)",false, false, 1707, 960, 2560, 1440)) return 1;
    if (!captureBucket("Bucket B (UP 3x A)",   false, true,   854, 480, 2560, 1440)) return 1;

    if (g_dummyPsoCount > 0) {
        printf("  [WIN10-COMPAT] Substituted %zu offline dummy PSOs during capture (inbox D3D12 fallback)\n", g_dummyPsoCount);
    }

    InterlockedExchangePointer(&devVt[11], reinterpret_cast<void*>(g_origCreateComputePSO));
    InterlockedExchangePointer(&devVt[13], reinterpret_cast<void*>(g_origCheckFeatureSupport));
    InterlockedExchangePointer(&devVt[47], reinterpret_cast<void*>(g_origCreatePSO2));
    if (g_emptyRootSig) {
        g_emptyRootSig->Release();
        g_emptyRootSig = nullptr;
    }
    dev->Release();
    adp->Release();
    fac->Release();
    FreeLibrary(hm);

    if (g_captured.empty()) {
        fprintf(stderr, "ERROR: No FSR 4.1.2 INT8 target shaders captured! Is this FSR 4.1.2 on RDNA 2 or RDNA 3?\n");
        return 1;
    }

    // Discover & decode BOTH RDNA 4 FP8 models (Model B for NativeAA..Perf, Model A for Ultra Performance 3x)
    printf("\n=== NoExcuse-SR: Discovering & Calibrating RDNA 4 FP8 Models (Model B + Model A) ===\n");
    std::vector<uint8_t> fp8BlobB, fp8BlobA;
    size_t fp8OffB = 0, fp8OffA = 0;
    if (!noexcuse::findFP8ModelBInDll(dllPath, fp8BlobB, &fp8OffB) ||
        !noexcuse::findFP8ModelAInDll(dllPath, fp8BlobA, &fp8OffA)) {
        fprintf(stderr, "ERROR: Could not locate RDNA 4 FP8 Model A/B inside %s\n", dllPath.c_str());
        return 1;
    }
    printf("  Found RDNA 4 FP8 Model B at DLL offset 0x%08zX (%zu bytes)\n", fp8OffB, fp8BlobB.size());
    printf("  Found RDNA 4 FP8 Model A at DLL offset 0x%08zX (%zu bytes)\n", fp8OffA, fp8BlobA.size());
    auto calT0 = std::chrono::steady_clock::now();
    noexcuse::FSR4ModelFP8 mFp8B = noexcuse::loadModelFP8(fp8BlobB.data());
    noexcuse::FSR4ModelFP8 mFp8A = noexcuse::loadModelFP8(fp8BlobA.data());
    noexcuse::NoExcuseModel neModelB = noexcuse::calibrateAndQuantize(mFp8B, 1.50f, false);
    noexcuse::NoExcuseModel neModelA = noexcuse::calibrateAndQuantize(mFp8A, 1.65f, true);
    if (turboMode) {
        noexcuse::fitTurboOddWeights(mFp8B, neModelB, false);
        noexcuse::fitTurboOddWeights(mFp8A, neModelA, true);
    }
    double calMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - calT0).count();
    printf("  Calibrated Model B (1.5x HR=1.50x) & Model A (3.0x 384x216 HR=1.65x) + Q3 MSE in %.1f ms\n", calMs);

    fs::path tmpDir = fs::temp_directory_path() / ("noexcuse_transpile_" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(tmpDir);

    // Secondary foolproof RDNA 2 auto-detection from captured stock pass11 threadgroup topology (NumThreads=(8,4,1))
    if (!useRdna2) {
        for (const auto& cs : g_captured) {
            if (cs.name == "fsr4_model_v07_fp8_no_scale_pass11") {
                std::string probeCso = (tmpDir / "probe_p11.cso").string();
                std::string probeLl  = (tmpDir / "probe_p11.ll").string();
                noexcuse::PassLayout probePl{};
                if (writeFileBytes(probeCso, cs.stockBytes) &&
                    runProcess(dxcPath, "-dumpbin \"" + probeCso + "\"", probeLl) &&
                    noexcuse::parseStockLayout(probeLl, probePl) &&
                    probePl.is2d8x4) {
                    useRdna2 = true;
                    printf("  Auto-Detect  : Navi2 stock pass11 (8,4,1) detected -> enabling RDNA 2 backend!\n");
                }
                break;
            }
        }
    }
    printf("  Target Arch  : %s%s\n",
        useRdna2 ? "RDNA 2 (v2.2.0 Hybrid FP16+INT8, 0-WMMA, 0-AmdExt, Wave64 dot2add/DP4A + 9KB half3 LDS)"
                 : "RDNA 3 (v2.2.0 Hybrid FP16+INT8, 0-WMMA, 0-AmdExt, Wave64 dot2add/DP4A + 9KB half3 LDS)",
        turboMode ? " + FSR4- (HW-12P+AG) + FSR4- Lite (QTR-12P+AG)" : "");

    std::string prepassNeHlslB  = (tmpDir / "prepass_ne_B.hlsl").string();
    std::string prepassNeHlslA  = (tmpDir / "prepass_ne_A.hlsl").string();
    std::string prepassHwHlslB  = (tmpDir / "prepass_hw_B.hlsl").string();
    std::string prepassHwHlslA  = (tmpDir / "prepass_hw_A.hlsl").string();
    std::string prepassQtrHlslB = (tmpDir / "prepass_qtr_B.hlsl").string();
    std::string prepassQtrHlslA = (tmpDir / "prepass_qtr_A.hlsl").string();
    if (!noexcuse::generatePrepassHLSL(neModelB, (shadersDir / "prepass_opt.hlsl").string(), prepassNeHlslB, false) ||
        !noexcuse::generatePrepassHLSL(neModelA, (shadersDir / "prepass_opt.hlsl").string(), prepassNeHlslA, false)) {
        fprintf(stderr, "ERROR: Failed to generate NoExcuse-SR prepass HLSL from %s\n", (shadersDir / "prepass_opt.hlsl").string().c_str());
        return 1;
    }
    if (turboMode &&
        (!noexcuse::generatePrepassHLSL(neModelB, (shadersDir / "prepass_opt.hlsl").string(), prepassHwHlslB, true) ||
         !noexcuse::generatePrepassHLSL(neModelA, (shadersDir / "prepass_opt.hlsl").string(), prepassHwHlslA, true) ||
         !noexcuse::generatePrepassQtrHLSL(neModelB, (shadersDir / "prepass_opt.hlsl").string(), prepassQtrHlslB) ||
         !noexcuse::generatePrepassQtrHLSL(neModelA, (shadersDir / "prepass_opt.hlsl").string(), prepassQtrHlslA))) {
        fprintf(stderr, "ERROR: Failed to generate NoExcuse-SR FSR4- / FSR4- Lite prepass HLSL\n");
        return 1;
    }

    struct BuiltEntry {
        fsr4opt::CacheEntryHeader hdr;
        std::vector<uint8_t> optBytes;
    };
    struct PendingEntry {
        size_t capIdx;
        uint32_t flags;
        std::string tag;
        std::string csoPath;
        size_t jobIdx;
    };
    std::vector<BuiltEntry> built;
    std::vector<PendingEntry> pending;
    std::vector<DxcJob> dxcJobs;
    bool allOk = true;

    auto queueCompile = [&](size_t capIdx, uint32_t flags, const std::string& tag,
                            const std::string& csoPath, const std::string& args) {
        size_t jIdx = dxcJobs.size();
        dxcJobs.push_back({ args, false });
        pending.push_back({ capIdx, flags, tag, csoPath, jIdx });
    };

    printf("\n=== Generating HLSL & Parallel-Compiling %zu NoExcuse-SR Shaders (FSR4+%s) ===\n",
        g_captured.size(), turboMode ? " + FSR4- + FSR4- Lite" : "");
    for (size_t i = 0; i < g_captured.size(); ++i) {
        const auto& cs = g_captured[i];
        const auto& neModel = cs.isModelA ? neModelA : neModelB;
        const std::string& prepassNeHlsl  = cs.isModelA ? prepassNeHlslA  : prepassNeHlslB;
        const std::string& prepassHwHlsl  = cs.isModelA ? prepassHwHlslA  : prepassHwHlslB;
        const std::string& prepassQtrHlsl = cs.isModelA ? prepassQtrHlslA : prepassQtrHlslB;
        const char* bucketTag = cs.is1080p ? (cs.isModelA ? "A3" : "A") : (cs.isModelA ? "B3" : "B");
        std::string fullTag = std::string(bucketTag) + ":" + cs.name;
        std::string baseTmp = (tmpDir / ("s_" + std::to_string(i))).string();
        std::string genHlsl = baseTmp + "_ne.hlsl";
        std::string optCso  = baseTmp + "_opt.cso";
        std::string hwHlsl  = baseTmp + "_hw.hlsl";
        std::string hwCso   = baseTmp + "_hw.cso";
        std::string qtrHlsl = baseTmp + "_qtr.hlsl";
        std::string qtrCso  = baseTmp + "_qtr.cso";
        uint32_t flags = (cs.is1080p ? fsr4opt::FLAG_BUCKET_1080P : 0u) | (cs.isModelA ? fsr4opt::FLAG_MODEL_A : 0u);
        uint32_t hwSharedFlags = flags | fsr4opt::FLAG_TURBO_ODD_VARIANT | fsr4opt::FLAG_TURBO_HALF_X | fsr4opt::FLAG_TURBO_HALF_Y;
        bool genOk = false;

        if (cs.name == "fsr4_model_v07_fp8_no_scale_prepass") {
            std::string commonArgs = std::string("-T cs_6_6 -E ") + cs.name + " -enable-16bit-types -O3 ";
            if (cs.is1080p) commonArgs += "-DBUCKET_1080P ";
            if (cs.createFlags & FFX_UPSCALE_ENABLE_DEPTH_INVERTED) commonArgs += "-DDEPTH_INVERTED ";
            if (cs.createFlags & FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS) commonArgs += "-DDISP_RES_MV ";
            if (cs.createFlags & FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION) commonArgs += "-DJITTER_CANCEL ";
            if (cs.dispatchFlags & FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB) commonArgs += "-DCOLOR_SRGB ";
            else if (cs.dispatchFlags & FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_PQ) commonArgs += "-DCOLOR_PQ ";
            else if (cs.createFlags & FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE) commonArgs += "-DNON_LINEAR ";
            else if (!(cs.createFlags & FFX_UPSCALE_ENABLE_AUTO_EXPOSURE)) commonArgs += "-DNO_AUTO_EXPOSURE ";
            char flTag[48]; snprintf(flTag, sizeof(flTag), "[0x%X/d%X]", cs.createFlags, cs.dispatchFlags);
            fullTag += flTag;
            queueCompile(i, flags, fullTag, optCso, commonArgs + "\"" + prepassNeHlsl + "\" -Fo \"" + optCso + "\"");
            if (turboMode) {
                queueCompile(i, flags | fsr4opt::FLAG_TURBO_ODD_VARIANT, fullTag + ":HW", hwCso,
                    commonArgs + "-DPREPASS_5TAP \"" + prepassHwHlsl + "\" -Fo \"" + hwCso + "\"");
                queueCompile(i, flags | fsr4opt::FLAG_LITE_VARIANT, fullTag + ":QTR", qtrCso,
                    commonArgs + "-DPREPASS_5TAP \"" + prepassQtrHlsl + "\" -Fo \"" + qtrCso + "\"");
            }
            genOk = true;
        } else if (cs.name == "fsr4_model_v07_fp8_no_scale_pass3") {
            genOk = noexcuse::generatePass3HLSL(neModel.p3_dn, cs.is1080p, genHlsl, false);
            if (genOk) queueCompile(i, flags, fullTag, optCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + genHlsl + "\" -Fo \"" + optCso + "\"");
            if (genOk && turboMode) {
                genOk = noexcuse::generatePass3HLSL(neModel.p3_dn_hw, cs.is1080p, hwHlsl, true);
                if (genOk) queueCompile(i, hwSharedFlags, fullTag + ":HW", hwCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + hwHlsl + "\" -Fo \"" + hwCso + "\"");
            }
        } else if (cs.name == "fsr4_model_v07_fp8_no_scale_pass6") {
            genOk = noexcuse::generatePass6RDNA2HLSL(neModel.p6_dn, cs.is1080p, genHlsl, false);
            if (genOk) queueCompile(i, flags, fullTag, optCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + genHlsl + "\" -Fo \"" + optCso + "\"");
            if (genOk && turboMode) {
                genOk = noexcuse::generatePass6RDNA2HLSL(neModel.p6_dn_hw, cs.is1080p, hwHlsl, true);
                if (genOk) queueCompile(i, hwSharedFlags, fullTag + ":HW", hwCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + hwHlsl + "\" -Fo \"" + hwCso + "\"");
            }
        } else if (cs.name == "fsr4_model_v07_fp8_no_scale_pass7") {
            genOk = noexcuse::generatePass64HLSL(neModel.p7, cs.name.c_str(), false, cs.is1080p, genHlsl, false);
            if (genOk) queueCompile(i, flags, fullTag, optCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + genHlsl + "\" -Fo \"" + optCso + "\"");
            if (genOk && turboMode) {
                genOk = noexcuse::generatePass64HLSL(neModel.p7_hw, cs.name.c_str(), false, cs.is1080p, hwHlsl, true);
                if (genOk) queueCompile(i, hwSharedFlags, fullTag + ":HW", hwCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + hwHlsl + "\" -Fo \"" + hwCso + "\"");
            }
        } else if (cs.name == "fsr4_model_v07_fp8_no_scale_pass8") {
            genOk = noexcuse::generatePass64HLSL(neModel.p8, cs.name.c_str(), true, cs.is1080p, genHlsl, false);
            if (genOk) queueCompile(i, flags, fullTag, optCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + genHlsl + "\" -Fo \"" + optCso + "\"");
            if (genOk && turboMode) {
                genOk = noexcuse::generatePass64HLSL(neModel.p8_hw, cs.name.c_str(), true, cs.is1080p, hwHlsl, true);
                if (genOk) queueCompile(i, hwSharedFlags, fullTag + ":HW", hwCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + hwHlsl + "\" -Fo \"" + hwCso + "\"");
            }
        } else if (cs.name == "fsr4_model_v07_fp8_no_scale_pass9") {
            genOk = noexcuse::generatePass9HLSL(neModel.p9, neModel.p9_up, cs.is1080p, genHlsl, false);
            if (genOk) queueCompile(i, flags, fullTag, optCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + genHlsl + "\" -Fo \"" + optCso + "\"");
            if (genOk && turboMode) {
                genOk = noexcuse::generatePass9HLSL(neModel.p9_hw, neModel.p9_up, cs.is1080p, hwHlsl, true);
                if (genOk) queueCompile(i, hwSharedFlags, fullTag + ":HW", hwCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + hwHlsl + "\" -Fo \"" + hwCso + "\"");
            }
        } else if (cs.name == "fsr4_model_v07_fp8_no_scale_pass11") {
            std::string stockCso = baseTmp + "_stock.cso";
            std::string stockLl  = baseTmp + "_stock.ll";
            noexcuse::PassLayout pl11{};
            if (writeFileBytes(stockCso, cs.stockBytes) &&
                runProcess(dxcPath, "-dumpbin \"" + stockCso + "\"", stockLl)) {
                noexcuse::parseStockLayout(stockLl, pl11);
            }
            genOk = noexcuse::generatePass11HLSL(neModel.p11, neModel.p11_up, cs.is1080p, genHlsl, pl11.is2d8x4, false);
            if (genOk) queueCompile(i, flags, fullTag, optCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + genHlsl + "\" -Fo \"" + optCso + "\"");
            if (genOk && turboMode) {
                genOk = noexcuse::generatePass11HLSL(neModel.p11_hw, neModel.p11_up, cs.is1080p, hwHlsl, pl11.is2d8x4, true);
                if (genOk) queueCompile(i, hwSharedFlags, fullTag + ":HW", hwCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + hwHlsl + "\" -Fo \"" + hwCso + "\"");
            }
        } else {
            std::string stockCso = baseTmp + "_stock.cso";
            std::string stockLl  = baseTmp + "_stock.ll";
            noexcuse::PassLayout pl{};
            if (writeFileBytes(stockCso, cs.stockBytes) &&
                runProcess(dxcPath, "-dumpbin \"" + stockCso + "\"", stockLl) &&
                noexcuse::parseStockLayout(stockLl, pl)) {
                if (cs.name == "fsr4_model_v07_fp8_no_scale_postpass") {
                    genOk = noexcuse::generatePostpassFP16HLSL(neModel, pl, genHlsl, 0u, false, false);
                    if (genOk) queueCompile(i, flags, fullTag, optCso, "-T cs_6_6 -E " + cs.name + " -enable-16bit-types -O3 \"" + genHlsl + "\" -Fo \"" + optCso + "\"");
                    if (genOk && turboMode) {
                        genOk = noexcuse::generatePostpassHwFP16HLSL(neModel, pl, hwHlsl, 0u, true) &&
                                noexcuse::generatePostpassQtrFP16HLSL(neModel, pl, qtrHlsl, 0u, true);
                        if (genOk) {
                            queueCompile(i, flags | fsr4opt::FLAG_TURBO_ODD_VARIANT, fullTag + ":HW", hwCso,
                                "-T cs_6_6 -E " + cs.name + " -enable-16bit-types -O3 \"" + hwHlsl + "\" -Fo \"" + hwCso + "\"");
                            queueCompile(i, flags | fsr4opt::FLAG_LITE_VARIANT, fullTag + ":QTR", qtrCso,
                                "-T cs_6_6 -E " + cs.name + " -enable-16bit-types -O3 \"" + qtrHlsl + "\" -Fo \"" + qtrCso + "\"");
                        }
                    }
                } else if (cs.name == "fsr4_model_v07_fp8_no_scale_pass1" ||
                           cs.name == "fsr4_model_v07_fp8_no_scale_pass2" ||
                           cs.name == "fsr4_model_v07_fp8_no_scale_pass12") {
                    const auto& qb   = (cs.name == "fsr4_model_v07_fp8_no_scale_pass1") ? neModel.p1
                                     : (cs.name == "fsr4_model_v07_fp8_no_scale_pass2") ? neModel.p2 : neModel.p12;
                    const auto& qbHw = (cs.name == "fsr4_model_v07_fp8_no_scale_pass1") ? neModel.p1_hw
                                     : (cs.name == "fsr4_model_v07_fp8_no_scale_pass2") ? neModel.p2_hw : neModel.p12_hw;
                    genOk = noexcuse::generatePass16HLSL(qb, pl, genHlsl, false);
                    if (genOk) queueCompile(i, flags, fullTag, optCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + genHlsl + "\" -Fo \"" + optCso + "\"");
                    if (genOk && turboMode) {
                        genOk = noexcuse::generatePass16HLSL(qbHw, pl, hwHlsl, true);
                        if (genOk) queueCompile(i, hwSharedFlags, fullTag + ":HW", hwCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + hwHlsl + "\" -Fo \"" + hwCso + "\"");
                    }
                } else if (cs.name == "fsr4_model_v07_fp8_no_scale_pass4" ||
                           cs.name == "fsr4_model_v07_fp8_no_scale_pass5" ||
                           cs.name == "fsr4_model_v07_fp8_no_scale_pass10") {
                    const auto& qb   = (cs.name == "fsr4_model_v07_fp8_no_scale_pass4") ? neModel.p4
                                     : (cs.name == "fsr4_model_v07_fp8_no_scale_pass5") ? neModel.p5 : neModel.p10;
                    const auto& qbHw = (cs.name == "fsr4_model_v07_fp8_no_scale_pass4") ? neModel.p4_hw
                                     : (cs.name == "fsr4_model_v07_fp8_no_scale_pass5") ? neModel.p5_hw : neModel.p10_hw;
                    genOk = noexcuse::generatePass32HLSL(qb, pl, genHlsl, false);
                    if (genOk) queueCompile(i, flags, fullTag, optCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + genHlsl + "\" -Fo \"" + optCso + "\"");
                    if (genOk && turboMode) {
                        genOk = noexcuse::generatePass32HLSL(qbHw, pl, hwHlsl, true);
                        if (genOk) queueCompile(i, hwSharedFlags, fullTag + ":HW", hwCso, "-T cs_6_6 -E " + cs.name + " -O3 \"" + hwHlsl + "\" -Fo \"" + hwCso + "\"");
                    }
                }
            }
        }
        if (!genOk) {
            fprintf(stderr, "  [%3zu/%3zu] GEN FAIL %-40s\n", i + 1, g_captured.size(), fullTag.c_str());
            allOk = false;
        }
    }

    auto dxcT0 = std::chrono::steady_clock::now();
    printf("  Compiling %zu DXIL shaders in parallel via dxc.exe...\n", dxcJobs.size());
    if (!runDxcBatch(dxcPath, dxcJobs)) allOk = false;
    double dxcSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - dxcT0).count();
    printf("  Parallel DXC finished in %.1f s\n", dxcSec);

    for (const auto& pe : pending) {
        const auto& cs = g_captured[pe.capIdx];
        std::vector<uint8_t> optBytes;
        if (dxcJobs[pe.jobIdx].ok && readFileBytes(pe.csoPath, optBytes)) {
            BuiltEntry be{};
            memset(&be.hdr, 0, sizeof(be.hdr));
            be.hdr.stockHash = cs.stockHash;
            be.hdr.stockSize = static_cast<uint32_t>(cs.stockBytes.size());
            be.hdr.optSize   = static_cast<uint32_t>(optBytes.size());
            be.hdr.flags     = pe.flags;
            strncpy(be.hdr.name, pe.tag.c_str(), sizeof(be.hdr.name) - 1);
            be.optBytes = std::move(optBytes);
            built.push_back(std::move(be));
        } else {
            fprintf(stderr, "  FAIL %-44s\n", pe.tag.c_str());
            allOk = false;
        }
    }

    std::error_code ec;
    fs::remove_all(tmpDir, ec);

    if (!allOk || built.empty()) {
        fprintf(stderr, "\nERROR: Transpilation failed (%zu/%zu succeeded).\n", built.size(), g_captured.size());
        return 1;
    }

    // Write binary cache file
    fsr4opt::CacheFileHeader fhdr{};
    fhdr.magic      = fsr4opt::CACHE_MAGIC;
    fhdr.version    = fsr4opt::CACHE_VERSION;
    fhdr.entryCount = static_cast<uint32_t>(built.size());
    fhdr.reserved   = 0;

    uint32_t curOff = static_cast<uint32_t>(sizeof(fsr4opt::CacheFileHeader) + built.size() * sizeof(fsr4opt::CacheEntryHeader));
    for (auto& be : built) {
        be.hdr.optOffset = curOff;
        curOff += be.hdr.optSize;
    }

    std::ofstream out(outBin, std::ios::binary);
    if (!out) {
        fprintf(stderr, "ERROR: Cannot write %s\n", outBin.c_str());
        return 1;
    }
    out.write(reinterpret_cast<const char*>(&fhdr), sizeof(fhdr));
    for (const auto& be : built) out.write(reinterpret_cast<const char*>(&be.hdr), sizeof(be.hdr));
    for (const auto& be : built) out.write(reinterpret_cast<const char*>(be.optBytes.data()), be.optBytes.size());
    out.close();

    printf("\n=== SUCCESS: Wrote %s (%zu shaders, %u bytes) ===\n", outBin.c_str(), built.size(), curOff);
    return 0;
}
