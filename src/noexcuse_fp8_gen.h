#pragma once
// NoExcuse-SR: RDNA 4 FP8-Derived Per-Channel INT8 + ReLU-256 Shader Generator for RDNA 3
//
// Reads the RDNA 4 FP8 E4M3FN model (fsr4_model_v07_fp8_no_scale, 131,072 B) locally from the
// user's official amd_fidelityfx_upscaler_dx12.dll (zero AMD weights or DXIL stored in source!),
// runs a fast (~300 ms) 256x144 FP8 calibration pass (HR=1.50x) + MSE-optimal weight quantization to compute
// optimal per-channel symmetric (zp=0) ScratchBuffer scales & full 256-level ReLU-shifted ([-128,+127]) hidden scales,
// folds input scales into FP8 weights & ReLU zero-point offsets into W3 biases, and emits
// optimized RDNA 3 HLSL (Wave64 dot4 + Wave32 Hardware INT8 WMMA 0x51000C28) for ALL 14 passes!

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <vector>
#include <string>
#include <fstream>
#include <sstream>
#include <algorithm>

namespace noexcuse {

// ============================================================================
// 1. Numeric Helpers (OCP FP8 E4M3FN, IEEE FP16, Packing, Hex-Exact Float Lit)
// ============================================================================
static inline float fp8_e4m3fn_to_f32(uint8_t b) {
    float s = (b & 0x80) ? -1.0f : 1.0f;
    int e = (b >> 3) & 0xF;
    int m = b & 0x7;
    if (e == 0) return s * (m / 8.0f) * ldexpf(1.0f, -6);
    if (e == 15 && m == 7) return 0.0f;
    return s * (1.0f + m / 8.0f) * ldexpf(1.0f, e - 7);
}

static inline uint8_t f32_to_fp8_e4m3fn(float x) {
    if (std::isnan(x)) return 0;
    uint8_t sign = (x < 0.0f) ? 0x80u : 0x00u;
    float ax = fabsf(x);
    if (ax >= 448.0f) return sign | 0x7Eu;
    if (ax == 0.0f) return sign;
    if (ax < 0.015625f) {
        int m = (int)nearbyintf(ax * 512.0f);
        if (m >= 8) return sign | 0x08u;
        return sign | (uint8_t)m;
    }
    int exp;
    float mant = frexpf(ax, &exp);
    int e_biased = (exp - 1) + 7;
    int m = (int)nearbyintf((mant * 2.0f - 1.0f) * 8.0f);
    if (m == 8) { m = 0; e_biased++; }
    if (e_biased >= 15 && m >= 7) return sign | 0x7Eu;
    return sign | (uint8_t)((e_biased << 3) | (m & 7));
}

static inline float q_fp8(float x) { return fp8_e4m3fn_to_f32(f32_to_fp8_e4m3fn(x)); }

static inline float fp16_to_f32(uint16_t h) {
    uint32_t s = (h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    if (e == 0) {
        if (m == 0) { float z; memcpy(&z, &s, 4); return z; }
        float v = (float)m * ldexpf(1.0f, -24);
        return (h & 0x8000u) ? -v : v;
    }
    if (e == 31) return 0.0f;
    uint32_t out = s | ((e + 112u) << 23) | (m << 13);
    float f; memcpy(&f, &out, 4); return f;
}

static inline uint16_t f32_to_f16_bits(float x) {
    uint32_t u; memcpy(&u, &x, 4);
    uint32_t s = (u >> 16) & 0x8000u;
    int e = (int)((u >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = u & 0x7FFFFFu;
    if (e <= 0) {
        if (e < -10) return (uint16_t)s;
        m |= 0x800000u;
        int sh = 14 - e;
        uint32_t roundBit = 1u << (sh - 1);
        uint32_t rm = (m + roundBit - 1 + ((m >> sh) & 1u)) >> sh;
        return (uint16_t)(s | rm);
    }
    if (e >= 31) return (uint16_t)(s | 0x7BFFu);
    uint32_t rm = m + 0xFFFu + ((m >> 13) & 1u);
    if (rm & 0x800000u) { rm = 0; e++; }
    if (e >= 31) return (uint16_t)(s | 0x7BFFu);
    return (uint16_t)(s | (e << 10) | (rm >> 13));
}

static inline void pack16_f16_u32(const float* src, uint32_t dst[8]) {
    for (int k = 0; k < 8; ++k) {
        uint16_t h0 = f32_to_f16_bits(src[k * 2 + 0]);
        uint16_t h1 = f32_to_f16_bits(src[k * 2 + 1]);
        dst[k] = (uint32_t)h0 | ((uint32_t)h1 << 16);
    }
}

static inline float q_fp16(float x) {
    return fp16_to_f32(f32_to_f16_bits(x));
}

static inline int8_t clamp_s8(int32_t v) { return (int8_t)(v < -128 ? -128 : (v > 127 ? 127 : v)); }
static inline int8_t quant_s8(float x, float invScale) { return clamp_s8((int32_t)nearbyintf(x * invScale)); }

static inline uint32_t pack4_s8(int8_t a, int8_t b, int8_t c, int8_t d) {
    return (uint32_t)(uint8_t)a | ((uint32_t)(uint8_t)b << 8) | ((uint32_t)(uint8_t)c << 16) | ((uint32_t)(uint8_t)d << 24);
}

static inline void pack16_s8(const int8_t* src, uint32_t dst[4]) {
    for (int k = 0; k < 4; ++k) dst[k] = pack4_s8(src[k*4+0], src[k*4+1], src[k*4+2], src[k*4+3]);
}

static inline void permuteEvenOdd16(const uint32_t src[4], uint32_t dst[4]) {
    uint8_t inB[16], outB[16];
    memcpy(inB, src, 16);
    for (int i = 0; i < 8; ++i) {
        outB[i]     = inB[i * 2];
        outB[8 + i] = inB[i * 2 + 1];
    }
    memcpy(dst, outB, 16);
}

static inline std::string u4Lit(const uint32_t w[4]) {
    char buf[80];
    snprintf(buf, sizeof(buf), "uint4(0x%08Xu,0x%08Xu,0x%08Xu,0x%08Xu)", w[0], w[1], w[2], w[3]);
    return buf;
}

static inline std::string fLit(float v) {
    uint32_t u; memcpy(&u, &v, 4);
    char buf[32];
    snprintf(buf, sizeof(buf), "asfloat(0x%08Xu)", u);
    return buf;
}

static inline std::string f4Lit(float a, float b, float c, float d) {
    uint32_t ua, ub, uc, ud;
    memcpy(&ua, &a, 4); memcpy(&ub, &b, 4); memcpy(&uc, &c, 4); memcpy(&ud, &d, 4);
    char buf[128];
    snprintf(buf, sizeof(buf), "asfloat(uint4(0x%08Xu,0x%08Xu,0x%08Xu,0x%08Xu))", ua, ub, uc, ud);
    return buf;
}

static inline void emitConstU4Array(std::ostringstream& os, const char* name, const std::vector<uint32_t>& flat4) {
    size_t n = flat4.size() / 4;
    os << "static const uint4 " << name << "[" << n << "] = {\n";
    for (size_t i = 0; i < n; ++i) {
        os << "    " << u4Lit(&flat4[i * 4]) << (i + 1 < n ? "," : "") << "\n";
    }
    os << "};\n";
}

static inline void emitConstF4Array(std::ostringstream& os, const char* name, const std::vector<float>& vals) {
    size_t n = vals.size() / 4;
    os << "static const float4 " << name << "[" << n << "] = {\n";
    for (size_t i = 0; i < n; ++i) {
        os << "    " << f4Lit(vals[i*4+0], vals[i*4+1], vals[i*4+2], vals[i*4+3]) << (i + 1 < n ? "," : "") << "\n";
    }
    os << "};\n";
}

// ============================================================================
// 2. Dynamic Discovery & Decoding of RDNA 4 FP8 Model (Zero Embedded Weights!)
// ============================================================================
struct ConvWeights {
    int OC = 0, IC = 0, T = 1, groups = 1;
    std::vector<float> w; // [groups][T][OC_g][IC_g]
    std::vector<float> b; // [OC]
};

struct BlockWeights {
    ConvWeights w1, w2, w3;
};

struct FSR4ModelFP8 {
    uint8_t pre_raw[1024]; // exact raw FP16 bytes for prepass
    float   pre_w[16][32];
    float   pre_b[16];
    BlockWeights p1, p2, p4, p5, p7, p8, p9, p10, p11, p12, pp;
    ConvWeights  p3_dn, p6_dn, p9_up, p11_up, pp_w4;
};

static inline bool isValidFp32BiasRange(const uint8_t* p, int cnt, float maxAbs, int minNz) {
    int nonZero = 0;
    for (int i = 0; i < cnt; ++i) {
        uint32_t u; memcpy(&u, p + i * 4, 4);
        uint32_t exp = (u >> 23) & 0xFFu;
        if (exp == 0xFFu) return false; // NaN/Inf
        if (exp == 0u && (u & 0x7FFFFFu) != 0u) return false; // Subnormal (rejects small positive INT32s!)
        float v; memcpy(&v, &u, 4);
        if (fabsf(v) > maxAbs) return false;
        if (fabsf(v) > 1e-5f) nonZero++;
    }
    return nonZero >= minNz;
}

static inline bool matchesFP8BlobSignature(const uint8_t* buf) {
    // 1. Alignment padding blocks (1088..1152 and 3520..3584) must be all 0
    for (int i = 1088; i < 1152; ++i) if (buf[i] != 0) return false;
    for (int i = 3520; i < 3584; ++i) if (buf[i] != 0) return false;
    // 2. Prepass FP16 weights (0..1024): zero FP16 NaN/Inf
    for (int i = 0; i < 512; ++i) {
        uint16_t h; memcpy(&h, buf + i * 2, 2);
        if ((h & 0x7C00u) == 0x7C00u) return false;
    }
    // 3. FP32 bias vectors (INT8 models store INT32 integers at 3456/7168/37632/130944 which fail immediately!)
    if (!isValidFp32BiasRange(buf + 1024,   16, 5.0f, 12)) return false;
    if (!isValidFp32BiasRange(buf + 3456,   16, 5.0f, 12)) return false;
    if (!isValidFp32BiasRange(buf + 7168,   16, 5.0f, 12)) return false;
    if (!isValidFp32BiasRange(buf + 37632,  32, 5.0f, 24)) return false;
    if (!isValidFp32BiasRange(buf + 130944, 32, 5.0f, 4))  return false;
    // 4. Zero FP8 NaNs (0x7F, 0xFF) in p1.w1 and pp_w4
    for (int i = 1152; i < 3456; ++i)     if ((buf[i] & 0x7Fu) == 0x7Fu) return false;
    for (int i = 130432; i < 130944; ++i) if ((buf[i] & 0x7Fu) == 0x7Fu) return false;
    return true;
}

static inline bool findFP8ModelInDll(const std::string& dllPath, bool wantModelA, std::vector<uint8_t>& outBlob, size_t* outOffset = nullptr) {
    std::ifstream f(dllPath, std::ios::binary);
    if (!f) return false;
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (d.size() < 131072) return false;

    std::vector<size_t> matches;
    for (size_t off = 0; off + 131072 <= d.size(); off += 16) {
        if (matchesFP8BlobSignature(&d[off])) {
            matches.push_back(off);
            off += 131072 - 16; // jump past this 128 KB blob
        }
    }
    if (matches.empty()) return false;
    // Slot 0 = Model A (Ultra Performance 3x), Slot 1+ = Model B (Primary: Native AA / Quality / Balanced / Performance)
    size_t chosen = wantModelA ? matches[0] : ((matches.size() >= 2) ? matches[1] : matches[0]);
    outBlob.assign(d.begin() + chosen, d.begin() + chosen + 131072);
    if (outOffset) *outOffset = chosen;
    return true;
}

static inline bool findFP8ModelAInDll(const std::string& dllPath, std::vector<uint8_t>& outBlob, size_t* outOffset = nullptr) {
    return findFP8ModelInDll(dllPath, true, outBlob, outOffset);
}

static inline bool findFP8ModelBInDll(const std::string& dllPath, std::vector<uint8_t>& outBlob, size_t* outOffset = nullptr) {
    return findFP8ModelInDll(dllPath, false, outBlob, outOffset);
}

static inline ConvWeights load_fp8_3x3(const uint8_t* buf, uint32_t wOff, uint32_t bOff, int groups) {
    ConvWeights c; c.OC = 16 * groups; c.IC = 16 * groups; c.T = 9; c.groups = groups;
    c.w.resize(groups * 9 * 256); c.b.resize(c.OC);
    for (int g = 0; g < groups; ++g)
        for (int t = 0; t < 9; ++t) {
            const uint8_t* src = buf + wOff + (g * 9 + t) * 256;
            for (int k = 0; k < 256; ++k) c.w[(g * 9 + t) * 256 + k] = fp8_e4m3fn_to_f32(src[k]);
        }
    memcpy(c.b.data(), buf + bOff, c.OC * 4);
    return c;
}

static inline ConvWeights load_fp8_1x1(const uint8_t* buf, uint32_t wOff, uint32_t bOff, int OC, int IC) {
    ConvWeights c; c.OC = OC; c.IC = IC; c.T = 1; c.groups = 1;
    c.w.resize(OC * IC); c.b.resize(OC);
    int ob = OC / 16, ib = IC / 16;
    for (int o = 0; o < ob; ++o)
        for (int i = 0; i < ib; ++i) {
            const uint8_t* src = buf + wOff + (o * ib + i) * 256;
            for (int r = 0; r < 16; ++r)
                for (int col = 0; col < 16; ++col)
                    c.w[(o * 16 + r) * IC + (i * 16 + col)] = fp8_e4m3fn_to_f32(src[r * 16 + col]);
        }
    memcpy(c.b.data(), buf + bOff, OC * 4);
    return c;
}

static inline ConvWeights load_fp8_dn(const uint8_t* buf, uint32_t wOff, uint32_t bOff, int OC, int IC, bool p6Order) {
    ConvWeights c; c.OC = OC; c.IC = IC; c.T = 4; c.groups = 1;
    c.w.resize(4 * OC * IC); c.b.resize(OC);
    int ob = OC / 16, ib = IC / 16;
    for (int t = 0; t < 4; ++t)
        for (int o = 0; o < ob; ++o)
            for (int i = 0; i < ib; ++i) {
                int blk = p6Order ? ((o * ib + i) * 4 + t) : ((o * 4 + t) * ib + i);
                const uint8_t* src = buf + wOff + blk * 256;
                for (int r = 0; r < 16; ++r)
                    for (int col = 0; col < 16; ++col)
                        c.w[(t * OC + o * 16 + r) * IC + (i * 16 + col)] = fp8_e4m3fn_to_f32(src[r * 16 + col]);
            }
    memcpy(c.b.data(), buf + bOff, OC * 4);
    return c;
}

static inline ConvWeights load_fp8_up(const uint8_t* buf, uint32_t wOff, uint32_t bOff, int OC, int IC) {
    ConvWeights c; c.OC = OC; c.IC = IC; c.T = 4; c.groups = 1;
    c.w.resize(4 * OC * IC); c.b.resize(OC);
    for (int k = 0; k < 4 * OC * IC; ++k) c.w[k] = fp8_e4m3fn_to_f32(buf[wOff + k]);
    memcpy(c.b.data(), buf + bOff, OC * 4);
    return c;
}

static inline FSR4ModelFP8 loadModelFP8(const uint8_t* fp8) {
    FSR4ModelFP8 m{};
    memcpy(m.pre_raw, fp8, 1024);
    for (int oc = 0; oc < 16; ++oc) {
        for (int ic = 0; ic < 16; ++ic) {
            uint16_t h0, h1;
            memcpy(&h0, fp8 + oc * 32 + ic * 2, 2);
            memcpy(&h1, fp8 + 512 + oc * 32 + ic * 2, 2);
            m.pre_w[oc][ic]      = fp16_to_f32(h0);
            m.pre_w[oc][16 + ic] = fp16_to_f32(h1);
        }
    }
    memcpy(m.pre_b, fp8 + 1024, 64);
    auto loadBlk = [&](uint32_t o1, uint32_t b1, uint32_t o2, uint32_t b2, uint32_t o3, uint32_t b3, int C, int grp) {
        BlockWeights bw;
        bw.w1 = load_fp8_3x3(fp8, o1, b1, grp);
        bw.w2 = load_fp8_1x1(fp8, o2, b2, C * 2, C);
        bw.w3 = load_fp8_1x1(fp8, o3, b3, C, C * 2);
        return bw;
    };
    m.p1     = loadBlk(1152,   3456,   3584,   4096,   4224,   4736,  16, 1);
    m.p2     = loadBlk(4864,   7168,   7296,   7808,   7936,   8448,  16, 1);
    m.p3_dn  = load_fp8_dn(fp8, 8576, 10624, 32, 16, false);
    m.p4     = loadBlk(10752,  13056,  13184,  15232,  15488,  17536, 32, 1);
    m.p5     = loadBlk(17664,  19968,  20096,  22144,  22400,  24448, 32, 1);
    m.p6_dn  = load_fp8_dn(fp8, 24576, 32768, 64, 32, true);
    m.p7     = loadBlk(33024,  37632,  37760,  45952,  46464,  54656, 64, 2);
    m.p8     = loadBlk(54912,  59520,  59648,  67840,  68352,  76544, 64, 2);
    m.p9     = loadBlk(76800,  81408,  81536,  89728,  90240,  98432, 64, 2);
    m.p9_up  = load_fp8_up(fp8, 98688, 106880, 32, 64);
    m.p10    = loadBlk(107008, 109312, 109440, 111488, 111744, 113792, 32, 1);
    m.p11    = loadBlk(113920, 116224, 116352, 118400, 118656, 120704, 32, 1);
    m.p11_up = load_fp8_up(fp8, 120832, 122880, 16, 32);
    m.p12    = loadBlk(123008, 125312, 125440, 125952, 126080, 126592, 16, 1);
    m.pp     = loadBlk(126720, 129024, 129152, 129664, 129792, 130304, 16, 1);
    // postpass W3 (129792, 16x32) is stored FLAT [OC=16][IC=32] in FP8 blob!
    for (int k = 0; k < 512; ++k) m.pp.w3.w[k] = fp8_e4m3fn_to_f32(fp8[129792 + k]);
    // postpass W4 (130432, 32x16) stores [sp][ker(0..3), rec(4..7)] with 8 shared biases at 130944!
    // Reorder to postpass canonical [sp][rec(0..3), ker(4..7)] (row ^ 4) and broadcast the 8 biases across sp=0..3!
    m.pp_w4.OC = 32; m.pp_w4.IC = 16; m.pp_w4.T = 1; m.pp_w4.groups = 1;
    m.pp_w4.w.resize(32 * 16); m.pp_w4.b.resize(32);
    float b4raw[8];
    memcpy(b4raw, fp8 + 130944, 32);
    for (int r = 0; r < 32; ++r) {
        int srcR = r ^ 4;
        for (int ic = 0; ic < 16; ++ic) m.pp_w4.w[r * 16 + ic] = fp8_e4m3fn_to_f32(fp8[130432 + srcR * 16 + ic]);
        m.pp_w4.b[r] = b4raw[srcR & 7];
    }
    return m;
}

// ============================================================================
// 3. Fast 256x144 Exact RDNA 4 FP8 Self-Calibration & Per-Channel Quantizer
// ============================================================================
enum ActId {
    ACT_PRE = 0,
    ACT_P1_S1, ACT_P1_H, ACT_P1_OUT,
    ACT_P2_S1, ACT_P2_H, ACT_P2_OUT,
    ACT_P3_OUT,
    ACT_P4_S1, ACT_P4_H, ACT_P4_OUT,
    ACT_P5_S1, ACT_P5_H, ACT_P5_OUT,
    ACT_P6_OUT,
    ACT_P7_S1, ACT_P7_H, ACT_P7_OUT,
    ACT_P8_S1, ACT_P8_H, ACT_P8_OUT,
    ACT_P9_S1, ACT_P9_H, ACT_P9_OUT, ACT_P9_UP,
    ACT_P10_S1, ACT_P10_H, ACT_P10_OUT,
    ACT_P11_S1, ACT_P11_H, ACT_P11_OUT, ACT_P11_UP,
    ACT_P12_S1, ACT_P12_H, ACT_P12_OUT,
    ACT_PP_S1, ACT_PP_H, ACT_PP_OUT,
    ACT_COUNT
};

struct CalTensor {
    int W = 0, H = 0, C = 0;
    std::vector<float> d;
    CalTensor() = default;
    CalTensor(int w, int h, int c) : W(w), H(h), C(c), d((size_t)w * h * c, 0.0f) {}
    float* ptr(int x, int y) { return &d[((size_t)y * W + x) * C]; }
    const float* ptr(int x, int y) const { return &d[((size_t)y * W + x) * C]; }
};

struct ActStats {
    int C = 0;
    bool isReLU = false;
    std::vector<float> chMin, chMax;
    void init(int c, bool relu) { C = c; isReLU = relu; chMin.assign(c, 1e9f); chMax.assign(c, -1e9f); }
    void observe(const CalTensor& t) {
        int N = t.W * t.H;
        for (int i = 0; i < N; ++i) {
            const float* p = &t.d[(size_t)i * C];
            for (int c = 0; c < C; ++c) {
                if (p[c] < chMin[c]) chMin[c] = p[c];
                if (p[c] > chMax[c]) chMax[c] = p[c];
            }
        }
    }
    float getScale(int c, float hr) const {
        if (isReLU) {
            float mx = std::max(chMax[c] * hr, 1e-4f);
            return mx / 255.0f;
        }
        float mx = std::max(std::max(fabsf(chMin[c]), fabsf(chMax[c])) * hr, 1e-4f);
        return mx / 127.0f;
    }
};

struct QuantConv {
    int OC = 0, IC = 0, T = 1, groups = 1;
    std::vector<int8_t> wq; // [groups][T][OC_g][IC_g]
    std::vector<float>  k;  // [OC] fused output scale multiplier
    std::vector<float>  d;  // [OC] fused output bias (with ReLU zp folded in!)
    std::vector<float>  ks; // [OC] fused skip scale (if residual)
};

struct QuantBlock {
    QuantConv w1, w2, w3;
};

struct FP16Block {
    BlockWeights raw;
    std::vector<float> inS;
    std::vector<float> outS;
};

struct NoExcuseModel {
    uint8_t pre_raw[1024];
    float   pre_b[16];
    float   inv_s_pre[16];
    float   inv_s_p12[16];
    float   odd_pw_w[16][32]; // Turbo Odd-frame PWLin [x0, ReLU(x0)] -> p12 (closed-form Ridge)
    float   odd_pw_b[16];
    QuantBlock p1, p2, p4, p5, p7, p8, p9, p10, p11, p12, pp;
    // Dedicated FSR4- (:HW) blocks: share 1x1 GPTQ w2/w3, use spatial-stride-safe Q3 MSE on 3x3 w1 & 2x2 dn!
    QuantBlock p1_hw, p2_hw, p4_hw, p5_hw, p7_hw, p8_hw, p9_hw, p10_hw, p11_hw, p12_hw;
    QuantBlock p1_flat; // Zero-sawtooth flat 3-pass FSR4- (prepass -> pass1_flat -> postpass)
    std::vector<float> s_pre, s_p1_h, s_p12;
    QuantConv  p3_dn, p6_dn, p9_up, p11_up, pp_w4;
    QuantConv  p3_dn_hw, p6_dn_hw;
    // Hybrid Internal-FP16 blocks (exact FP8 weights + ScratchBuffer INT8 scales!)
    FP16Block   p1_f16, p2_f16, p12_f16, pp_f16;
    ConvWeights pp_w4_f16;
};

static inline bool solveSpdSmall(int n, int m, std::vector<double>& A, std::vector<double>& B) {
    for (int i = 0; i < n; ++i) {
        for (int j = 0; j <= i; ++j) {
            double s = A[(size_t)i * n + j];
            for (int k = 0; k < j; ++k) s -= A[(size_t)i * n + k] * A[(size_t)j * n + k];
            if (i == j) { if (s <= 1e-12) return false; A[(size_t)i * n + j] = sqrt(s); }
            else A[(size_t)i * n + j] = s / A[(size_t)j * n + j];
        }
    }
    for (int col = 0; col < m; ++col) {
        for (int i = 0; i < n; ++i) {
            double s = B[(size_t)i * m + col];
            for (int k = 0; k < i; ++k) s -= A[(size_t)i * n + k] * B[(size_t)k * m + col];
            B[(size_t)i * m + col] = s / A[(size_t)i * n + i];
        }
        for (int i = n - 1; i >= 0; --i) {
            double s = B[(size_t)i * m + col];
            for (int k = i + 1; k < n; ++k) s -= A[(size_t)k * n + i] * B[(size_t)k * m + col];
            B[(size_t)i * m + col] = s / A[(size_t)i * n + i];
        }
    }
    return true;
}

static inline float cal_to_log(float x) {
    return std::max(log2f(std::max(x, 0.0f) * 150.0f + 1.0f) * 0.08137548f, 0.0f);
}

static inline void cal_sample_bilin(const std::vector<float>& img, int W, int H, int C, float fx, float fy, float* out) {
    fx = std::min(std::max(fx, 0.0f), (float)(W - 1));
    fy = std::min(std::max(fy, 0.0f), (float)(H - 1));
    int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
    int x1 = std::min(x0 + 1, W - 1), y1 = std::min(y0 + 1, H - 1);
    float wx = fx - x0, wy = fy - y0;
    for (int c = 0; c < C; ++c) {
        float v00 = img[((size_t)y0*W + x0)*C + c], v10 = img[((size_t)y0*W + x1)*C + c];
        float v01 = img[((size_t)y1*W + x0)*C + c], v11 = img[((size_t)y1*W + x1)*C + c];
        out[c] = (v00*(1-wx) + v10*wx)*(1-wy) + (v01*(1-wx) + v11*wx)*wy;
    }
}

static inline CalTensor cal_conv3x3(const CalTensor& in, const ConvWeights& cw) {
    int W = in.W, H = in.H, G = cw.groups, OCg = cw.OC / G, ICg = cw.IC / G;
    CalTensor out(W, H, cw.OC);
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
        float* dst = out.ptr(x, y);
        for (int oc = 0; oc < cw.OC; ++oc) dst[oc] = cw.b[oc];
        for (int dy = -1; dy <= 1; ++dy) {
            int sy = y + dy; if (sy < 0 || sy >= H) continue;
            for (int dx = -1; dx <= 1; ++dx) {
                int sx = x + dx; if (sx < 0 || sx >= W) continue;
                int t = (dy + 1) * 3 + (dx + 1);
                const float* src = in.ptr(sx, sy);
                for (int g = 0; g < G; ++g) {
                    const float* sg = src + g * ICg;
                    float* dg = dst + g * OCg;
                    const float* wg = &cw.w[(size_t)(g * 9 + t) * OCg * ICg];
                    for (int oc = 0; oc < OCg; ++oc) {
                        float acc = dg[oc];
                        const float* wr = wg + oc * ICg;
                        for (int ic = 0; ic < ICg; ++ic) acc += wr[ic] * sg[ic];
                        dg[oc] = acc;
                    }
                }
            }
        }
    }
    return out;
}

static inline CalTensor cal_conv1x1(const CalTensor& in, const ConvWeights& cw, bool relu, const CalTensor* res = nullptr) {
    int W = in.W, H = in.H, OC = cw.OC, IC = cw.IC;
    CalTensor out(W, H, OC);
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
        const float* src = in.ptr(x, y);
        float* dst = out.ptr(x, y);
        const float* rp = res ? res->ptr(x, y) : nullptr;
        for (int oc = 0; oc < OC; ++oc) {
            float acc = cw.b[oc];
            const float* wr = &cw.w[(size_t)oc * IC];
            for (int ic = 0; ic < IC; ++ic) acc += wr[ic] * src[ic];
            if (relu && acc < 0.0f) acc = 0.0f;
            if (rp) acc += rp[oc];
            dst[oc] = acc;
        }
    }
    return out;
}

static inline CalTensor cal_dn(const CalTensor& in, const ConvWeights& cw) {
    int oW = in.W / 2, oH = in.H / 2, OC = cw.OC, IC = cw.IC;
    CalTensor out(oW, oH, OC);
    for (int y = 0; y < oH; ++y) for (int x = 0; x < oW; ++x) {
        float* dst = out.ptr(x, y);
        for (int oc = 0; oc < OC; ++oc) dst[oc] = cw.b[oc];
        for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
            const float* src = in.ptr(x * 2 + dx, y * 2 + dy);
            const float* wt = &cw.w[(size_t)(dy * 2 + dx) * OC * IC];
            for (int oc = 0; oc < OC; ++oc) {
                float acc = dst[oc]; const float* wr = wt + oc * IC;
                for (int ic = 0; ic < IC; ++ic) acc += wr[ic] * src[ic];
                dst[oc] = acc;
            }
        }
    }
    return out;
}

static inline CalTensor cal_up(const CalTensor& in, const CalTensor& skip, const ConvWeights& cw) {
    int oW = skip.W, oH = skip.H, OC = cw.OC, IC = cw.IC;
    CalTensor out(oW, oH, OC);
    for (int y = 0; y < in.H; ++y) for (int x = 0; x < in.W; ++x) {
        const float* src = in.ptr(x, y);
        for (int dy = 0; dy < 2; ++dy) {
            int oy = y * 2 + dy; if (oy >= oH) continue;
            for (int dx = 0; dx < 2; ++dx) {
                int ox = x * 2 + dx; if (ox >= oW) continue;
                const float* sk = skip.ptr(ox, oy);
                float* dst = out.ptr(ox, oy);
                const float* wt = &cw.w[(size_t)(dy * 2 + dx) * OC * IC];
                for (int oc = 0; oc < OC; ++oc) {
                    float acc = cw.b[oc]; const float* wr = wt + oc * IC;
                    for (int ic = 0; ic < IC; ++ic) acc += wr[ic] * src[ic];
                    dst[oc] = acc + sk[oc];
                }
            }
        }
    }
    return out;
}

struct LayerStat {
    int G = 1, K = 0; // K = T * ICg
    std::vector<double> H;   // [G][K*K]
    std::vector<double> mu;  // [G][K]
    double count = 0.0;
    void init(int g, int k) { G = g; K = k; H.assign((size_t)g * k * k, 0.0); mu.assign((size_t)g * k, 0.0); count = 0.0; }
};

static inline void accumLayer3x3(const CalTensor& in, int G, LayerStat& ls) {
    int W = in.W, H = in.H, ICg = in.C / G, K = 9 * ICg;
    if (ls.K == 0) ls.init(G, K);
    std::vector<double> u(K);
    int stride = (W * H > 4096) ? 2 : 1;
    for (int y = 0; y < H; y += stride) for (int x = 0; x < W; x += stride) {
        for (int g = 0; g < G; ++g) {
            for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                int t = (dy + 1) * 3 + (dx + 1);
                int sy = y + dy, sx = x + dx;
                if (sy >= 0 && sy < H && sx >= 0 && sx < W) {
                    const float* sp = in.ptr(sx, sy) + g * ICg;
                    for (int ic = 0; ic < ICg; ++ic) u[(size_t)t * ICg + ic] = sp[ic];
                } else {
                    for (int ic = 0; ic < ICg; ++ic) u[(size_t)t * ICg + ic] = 0.0;
                }
            }
            double* Hp = &ls.H[(size_t)g * K * K];
            double* mp = &ls.mu[(size_t)g * K];
            for (int i = 0; i < K; ++i) {
                double ui = u[i]; mp[i] += ui;
                double* Hrow = Hp + (size_t)i * K;
                for (int j = i; j < K; ++j) Hrow[j] += ui * u[j];
            }
        }
        ls.count += 1.0;
    }
}

static inline void accumLayer1x1(const CalTensor& in, LayerStat& ls) {
    int N = in.W * in.H, K = in.C;
    if (ls.K == 0) ls.init(1, K);
    int stride = (N > 4096) ? 2 : 1;
    double* Hp = ls.H.data(); double* mp = ls.mu.data();
    for (int p = 0; p < N; p += stride) {
        const float* sp = &in.d[(size_t)p * K];
        for (int i = 0; i < K; ++i) {
            double ui = sp[i]; mp[i] += ui;
            double* Hrow = Hp + (size_t)i * K;
            for (int j = i; j < K; ++j) Hrow[j] += ui * sp[j];
        }
        ls.count += 1.0;
    }
}

static inline void accumLayerDn(const CalTensor& in, LayerStat& ls) {
    int oW = in.W / 2, oH = in.H / 2, IC = in.C, K = 4 * IC;
    if (ls.K == 0) ls.init(1, K);
    std::vector<double> u(K);
    double* Hp = ls.H.data(); double* mp = ls.mu.data();
    for (int y = 0; y < oH; ++y) for (int x = 0; x < oW; ++x) {
        for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
            int t = dy * 2 + dx;
            const float* sp = in.ptr(x * 2 + dx, y * 2 + dy);
            for (int ic = 0; ic < IC; ++ic) u[(size_t)t * IC + ic] = sp[ic];
        }
        for (int i = 0; i < K; ++i) {
            double ui = u[i]; mp[i] += ui;
            double* Hrow = Hp + (size_t)i * K;
            for (int j = i; j < K; ++j) Hrow[j] += ui * u[j];
        }
        ls.count += 1.0;
    }
}

static inline void mirrorLayerH(LayerStat& ls) {
    int K = ls.K;
    for (int g = 0; g < ls.G; ++g) {
        double* Hp = &ls.H[(size_t)g * K * K];
        for (int i = 0; i < K; ++i)
            for (int j = 0; j < i; ++j) Hp[(size_t)i * K + j] = Hp[(size_t)j * K + i];
    }
}

static inline QuantConv quantizeConv(
    const ConvWeights& cw,
    const std::vector<float>& inS, bool inIsReLU,
    const std::vector<float>* outS, bool outIsReLU,
    const std::vector<float>* skipS,
    const std::vector<float>* logitGain = nullptr,
    const LayerStat* ls = nullptr)
{
    QuantConv q;
    q.OC = cw.OC; q.IC = cw.IC; q.T = cw.T; q.groups = cw.groups;
    int G = cw.groups, OCg = cw.OC / G, ICg = cw.IC / G, T = cw.T, K = T * ICg;
    q.wq.resize(cw.w.size());
    q.k.resize(cw.OC);
    q.d.resize(cw.OC);
    if (skipS) q.ks.resize(cw.OC);

    const double kGptqDamp = 0.05;
    for (int g = 0; g < G; ++g) {
        std::vector<double> Hdiag(K, 1.0), muU(K, 0.0), LhInv;
        bool hasGptq = false;
        if (ls && ls->count > 0.0 && ls->K == K && ls->G == G) {
            double invN = 1.0 / ls->count;
            double diagSum = 0.0;
            for (int i = 0; i < K; ++i) {
                int ic = i % ICg;
                double sc = 1.0 / (double)inS[g * ICg + ic];
                muU[i] = ls->mu[(size_t)g * K + i] * invN * sc;
                Hdiag[i] = ls->H[(size_t)g * K * K + (size_t)i * K + i] * invN * sc * sc;
                diagSum += Hdiag[i];
            }
            std::vector<double> Hmat((size_t)K * K, 0.0);
            double lam = kGptqDamp * std::max(diagSum / (double)K, 1e-6);
            for (int i = 0; i < K; ++i) {
                int icI = i % ICg; double scI = 1.0 / (double)inS[g * ICg + icI];
                for (int j = 0; j < K; ++j) {
                    int icJ = j % ICg; double scJ = 1.0 / (double)inS[g * ICg + icJ];
                    Hmat[(size_t)i * K + j] = ls->H[(size_t)g * K * K + (size_t)i * K + j] * invN * scI * scJ;
                }
                Hmat[(size_t)i * K + i] += lam;
            }
            std::vector<double> Hinv((size_t)K * K, 0.0);
            for (int i = 0; i < K; ++i) Hinv[(size_t)i * K + i] = 1.0;
            if (solveSpdSmall(K, K, Hmat, Hinv)) {
                LhInv = std::move(Hinv);
                bool okChol = true;
                for (int j = 0; j < K; ++j) {
                    double piv = LhInv[(size_t)j * K + j];
                    if (piv <= 1e-12) { okChol = false; break; }
                    double invSqrt = 1.0 / sqrt(piv);
                    LhInv[(size_t)j * K + j] = sqrt(piv);
                    for (int k = j + 1; k < K; ++k) LhInv[(size_t)j * K + k] *= invSqrt;
                    for (int r = j + 1; r < K; ++r) {
                        double ujr = LhInv[(size_t)j * K + r];
                        for (int c = r; c < K; ++c) LhInv[(size_t)r * K + c] -= ujr * LhInv[(size_t)j * K + c];
                    }
                }
                hasGptq = okChol;
            }
        }

        for (int oc = 0; oc < OCg; ++oc) {
            int ocTot = g * OCg + oc;
            float maxAbs = 1e-7f;
            std::vector<float> vals(K);
            for (int t = 0; t < T; ++t) {
                for (int ic = 0; ic < ICg; ++ic) {
                    float val = cw.w[(size_t)((g * T + t) * OCg + oc) * ICg + ic] * inS[g * ICg + ic];
                    vals[(size_t)t * ICg + ic] = val;
                    float av = fabsf(val);
                    if (av > maxAbs) maxAbs = av;
                }
            }
            // Hessian-weighted Q3 MSE per-channel weight scale shrinkage (0.000 ms GPU cost)
            float sw = maxAbs / 127.0f;
            double bestErr = 1e30;
            for (int st = 0; st <= 12; ++st) {
                float alpha = 0.76f + 0.02f * st;
                float candSw = (maxAbs * alpha) / 127.0f;
                float invCand = 1.0f / candSw;
                double err = 0.0;
                for (int i = 0; i < K; ++i) {
                    double qv = (double)quant_s8(vals[i], invCand) * candSw;
                    double df = (double)vals[i] - qv;
                    err += df * df * (hasGptq ? std::max(Hdiag[i], 1e-4) : 1.0);
                }
                if (err < bestErr) { bestErr = err; sw = candSw; }
            }
            float invSw = 1.0f / sw;
            std::vector<int8_t> wqRow(K);
            if (hasGptq) {
                // GPTQ (H = X X^T + 0.05*diag_mean*I) channel error compensation
                std::vector<double> wCur(K);
                for (int i = 0; i < K; ++i) wCur[i] = vals[i];
                for (int j = 0; j < K; ++j) {
                    int8_t wv = quant_s8((float)wCur[j], invSw);
                    wqRow[j] = wv;
                    double err = (wCur[j] - (double)wv * sw) / LhInv[(size_t)j * K + j];
                    for (int k = j + 1; k < K; ++k) wCur[k] -= err * LhInv[(size_t)j * K + k];
                }
            } else {
                for (int i = 0; i < K; ++i) wqRow[i] = quant_s8(vals[i], invSw);
            }

            int32_t sumWq = 0;
            double dcErr = 0.0;
            for (int t = 0; t < T; ++t) {
                for (int ic = 0; ic < ICg; ++ic) {
                    int i = t * ICg + ic;
                    size_t idx = (size_t)((g * T + t) * OCg + oc) * ICg + ic;
                    q.wq[idx] = wqRow[i];
                    sumWq += (int32_t)wqRow[i];
                    dcErr += ((double)vals[i] - (double)wqRow[i] * sw) * muU[i];
                }
            }
            float bEff = cw.b[ocTot];
            if (inIsReLU) bEff += 128.0f * sw * (float)sumWq;
            (void)dcErr; // Pure GPTQ (no calibration-mean DC shift -> preserves dark scenes like NeonHDR/DarkFog!)

            if (outS) {
                float invOut = 1.0f / (*outS)[ocTot];
                q.k[ocTot] = sw * invOut;
                q.d[ocTot] = bEff * invOut - (outIsReLU ? 128.0f : 0.0f);
                if (skipS) q.ks[ocTot] = (*skipS)[ocTot] * invOut;
            } else {
                float lg = logitGain ? (*logitGain)[ocTot] : 1.0f;
                q.k[ocTot] = sw * lg;
                q.d[ocTot] = bEff * lg;
            }
        }
    }
    return q;
}

static inline NoExcuseModel calibrateAndQuantize(const FSR4ModelFP8& m, float hr = 1.50f, bool isModelA = false) {
    const int chs[ACT_COUNT] = {
        16, 16,32,16, 16,32,16, 32,
        16,64,32, 16,64,32, 64,
        32,128,64, 32,128,64, 32,128,64,32,
        16,64,32, 16,64,32,16,
        16,32,16, 16,32,16
    };
    const bool relus[ACT_COUNT] = {
        false, false,true,false, false,true,false, false,
        false,true,false, false,true,false, false,
        false,true,false, false,true,false, false,true,false,false,
        false,true,false, false,true,false,false,
        false,true,false, false,true,false
    };
    ActStats st[ACT_COUNT];
    for (int i = 0; i < ACT_COUNT; ++i) st[i].init(chs[i], relus[i]);

    enum LStatId {
        LS_P1_W1, LS_P1_W2, LS_P1_W3, LS_P2_W1, LS_P2_W2, LS_P2_W3, LS_P3_DN,
        LS_P4_W1, LS_P4_W2, LS_P4_W3, LS_P5_W1, LS_P5_W2, LS_P5_W3, LS_P6_DN,
        LS_P7_W1, LS_P7_W2, LS_P7_W3, LS_P8_W1, LS_P8_W2, LS_P8_W3, LS_P9_W1, LS_P9_W2, LS_P9_W3,
        LS_P10_W1, LS_P10_W2, LS_P10_W3, LS_P11_W1, LS_P11_W2, LS_P11_W3,
        LS_P12_W1, LS_P12_W2, LS_P12_W3, LS_COUNT
    };
    LayerStat lstat[LS_COUNT];

    auto obsFp8 = [&](CalTensor& t, ActId id) {
        st[id].observe(t);
        for (float& v : t.d) v = q_fp8(v);
    };
    auto runBlk = [&](const CalTensor& in, const BlockWeights& bw, ActId s1Id, ActId hId, ActId outId, int l1, int l2, int l3) {
        if (l1 >= 0) {
            CalTensor inW1(in.W, in.H, bw.w1.IC);
            for (int i = 0; i < in.W * in.H; ++i) memcpy(&inW1.d[(size_t)i * bw.w1.IC], &in.d[(size_t)i * in.C], bw.w1.IC * 4);
            accumLayer3x3(inW1, bw.w1.groups, lstat[l1]);
        }
        CalTensor s1 = cal_conv3x3(in, bw.w1); obsFp8(s1, s1Id);
        CalTensor w2In(in.W, in.H, in.C);
        int spC = bw.w1.OC;
        for (int y = 0; y < in.H; ++y) for (int x = 0; x < in.W; ++x) {
            float* d = w2In.ptr(x, y);
            memcpy(d, s1.ptr(x, y), spC * 4);
            if (in.C > spC) memcpy(d + spC, in.ptr(x, y) + spC, (in.C - spC) * 4);
        }
        if (l2 >= 0) accumLayer1x1(w2In, lstat[l2]);
        CalTensor h = cal_conv1x1(w2In, bw.w2, true); obsFp8(h, hId);
        if (l3 >= 0) accumLayer1x1(h, lstat[l3]);
        CalTensor out = cal_conv1x1(h, bw.w3, false, &in); obsFp8(out, outId);
        return out;
    };

    // Model B: 3 diverse scenes at 1.5x (171x96->256x144) â€” proven optimal for both 1.5x Quality (+1.06 dB) and 2.0x Perf (+1.56 dB, +4.81 dB MoireHF).
    // Model A (3.0x UP): 3 diverse scenes at 3.0x with 128x72->384x216 so fine wires/speculars are not aliased away during calibration.
    const int W = isModelA ? 384 : 256;
    const int H = isModelA ? 216 : 144;
    const int lrW = isModelA ? 128 : 171;
    const int lrH = isModelA ? 72  : 96;
    const int hW = W / 2, hH = H / 2;
    const float scX = (float)W / lrW, scY = (float)H / lrH, invScX = 1.0f / scX, invScY = 1.0f / scY;
    const float K_GAUSS_C = -3.26549f;
    const float hxJ[3] = {0.0f, -0.25f, 0.25f}, hyJ[3] = {0.0f, 0.25f, -0.25f};

    for (int sid = 0; sid < 3; ++sid) {
        std::vector<float> histColor((size_t)W * H * 3, 0.0f);
        std::vector<float> recState((size_t)W * H * 4, 0.0f);
        for (int fr = 0; fr < 3; ++fr) {
            float jx = hxJ[fr], jy = hyJ[fr];
            float panX = fr * 1.5f, panY = fr * 0.75f;
            std::vector<float> lrCol((size_t)lrW * lrH * 3);
            for (int y = 0; y < lrH; ++y) for (int x = 0; x < lrW; ++x) {
                float u = (x + 0.5f - jx) / lrW + panX / W;
                float v = (y + 0.5f - jy) / lrH + panY / H;
                float r = 0, g = 0, b = 0;
                if (sid == 0) {
                    r = 0.01f + 0.03f * (1.0f - v); g = 0.012f + 0.025f * (1.0f - v); b = 0.02f + 0.05f * (1.0f - v);
                    float d1 = hypotf((u - 0.35f) * 1.77f, v - 0.35f);
                    float d2 = hypotf((u - 0.72f) * 1.77f, v - 0.55f);
                    if (d1 < 0.08f) { float s = expf(-d1 * d1 * 600.0f); r += 12.0f * s; g += 1.5f * s; b += 8.0f * s; }
                    if (d2 < 0.06f) { float s = expf(-d2 * d2 * 900.0f); r += 1.0f * s; g += 9.0f * s; b += 14.0f * s; }
                    float wire = fabsf((v - 0.4f) - 0.08f * sinf(u * 12.0f));
                    if (wire < 0.0025f) { r = 0.002f; g = 0.002f; b = 0.003f; }
                    if (u > 0.12f && u < 0.28f && v > 0.45f && v < 0.85f) {
                        int gx = (int)(u * 80.0f) & 1, gy = (int)(v * 60.0f) & 1;
                        float br = (gx ^ gy) ? 0.45f : 0.02f; r += br; g += br * 0.85f; b += br * 0.6f;
                    }
                } else if (sid == 1) {
                    r = 0.15f + 0.4f * (1.0f - v); g = 0.28f + 0.45f * (1.0f - v); b = 0.55f + 0.4f * (1.0f - v);
                    if (v > 0.42f) {
                        float t = sinf(u * 180.0f + sinf(v * 90.0f) * 2.0f) * cosf(v * 140.0f);
                        r = 0.06f + 0.14f * (0.5f + 0.5f * t); g = 0.12f + 0.25f * (0.5f + 0.5f * t); b = 0.04f + 0.08f * (0.5f + 0.5f * t);
                    }
                    if (v > 0.72f && fabsf(u - 0.5f) < 0.35f) {
                        float chk = sinf(u * 160.0f) * sinf(v * 160.0f);
                        float br = (chk > 0.0f) ? 0.85f : 0.08f; r = br; g = br * 0.96f; b = br * 0.9f;
                    }
                } else {
                    r = 0.002f + 0.015f * u; g = 0.002f + 0.012f * v; b = 0.003f + 0.018f * (1.0f - u);
                    float sp = expf(-((u - 0.55f)*(u - 0.55f) + (v - 0.42f)*(v - 0.42f)) * 800.0f);
                    r += 35.0f * sp; g += 28.0f * sp; b += 18.0f * sp;
                    if (v > 0.65f && v < 0.72f && u > 0.2f && u < 0.8f) {
                        int ch = (int)(u * 200.0f) % 4;
                        if (ch == 0 || ch == 1) { r = 0.95f; g = 0.95f; b = 0.95f; }
                    }
                }
                lrCol[((size_t)y * lrW + x) * 3 + 0] = r;
                lrCol[((size_t)y * lrW + x) * 3 + 1] = g;
                lrCol[((size_t)y * lrW + x) * 3 + 2] = b;
            }

            std::vector<float> reproj((size_t)W * H * 3), feat((size_t)W * H * 8, 0.0f);
            for (int py = 0; py < H; ++py) for (int px = 0; px < W; ++px) {
                float lrX = px * invScX + (invScX * 0.5f - 0.5f) + jx;
                float lrY = py * invScY + (invScY * 0.5f - 0.5f) + jy;
                int p0x = (int)floorf(lrX), p0y = (int)floorf(lrY), p1x = p0x + 1, p1y = p0y + 1;
                int c0x = std::min(std::max(p0x, 0), lrW - 1), c0y = std::min(std::max(p0y, 0), lrH - 1);
                int c1x = std::min(std::max(p1x, 0), lrW - 1), c1y = std::min(std::max(p1y, 0), lrH - 1);
                float dx0 = (p0x - lrX) * scX, dx1 = (p1x - lrX) * scX, dy0 = (p0y - lrY) * scY, dy1 = (p1y - lrY) * scY;
                float wx0 = exp2f(dx0*dx0*K_GAUSS_C), wx1 = exp2f(dx1*dx1*K_GAUSS_C);
                float wy0 = exp2f(dy0*dy0*K_GAUSS_C), wy1 = exp2f(dy1*dy1*K_GAUSS_C);
                float w00 = wy0*wx0, w10 = wy0*wx1, w01 = wy1*wx0, w11 = wy1*wx1;
                float wSum = w00 + w10 + w01 + w11, wMax = std::max(std::max(w00, w10), std::max(w01, w11));
                float cur[3];
                for (int c = 0; c < 3; ++c)
                    cur[c] = (w00*cal_to_log(lrCol[((size_t)c0y*lrW+c0x)*3+c]) + w10*cal_to_log(lrCol[((size_t)c0y*lrW+c1x)*3+c])
                            + w01*cal_to_log(lrCol[((size_t)c1y*lrW+c0x)*3+c]) + w11*cal_to_log(lrCol[((size_t)c1y*lrW+c1x)*3+c])) / wSum;
                float alpha = wMax * 0.1f, hist[3] = {cur[0], cur[1], cur[2]}, rec[4] = {0, 0, 0, 0};
                if (fr > 0) {
                    float rpx = px - 1.5f, rpy = py - 0.75f;
                    if (rpx >= 0 && rpx <= W - 1 && rpy >= 0 && rpy <= H - 1) {
                        cal_sample_bilin(histColor, W, H, 3, rpx, rpy, hist);
                        cal_sample_bilin(recState,  W, H, 4, rpx, rpy, rec);
                    } else hist[0] = hist[1] = hist[2] = 0.0f;
                    for (int c = 0; c < 3; ++c) hist[c] = std::max(hist[c], 0.0f) * (1.0f - alpha) + cur[c] * alpha;
                }
                for (int c = 0; c < 3; ++c) reproj[((size_t)py*W + px)*3 + c] = q_fp16(hist[c]);
                float yCur  = cur[0]*0.2126f + cur[1]*0.7152f + cur[2]*0.0722f;
                float yHist = hist[0]*0.2126f + hist[1]*0.7152f + hist[2]*0.0722f;
                float dB = ((cur[2] - yCur) - (hist[2] - yHist)) * 0.538909f;
                float dR = ((cur[0] - yCur) - (hist[0] - yHist)) * 0.635001f;
                float* fp = &feat[((size_t)py*W + px)*8];
                fp[0] = q_fp16(yCur*2 - 1); fp[1] = q_fp16(yHist*2 - 1); fp[2] = q_fp16(sqrtf(dR*dR + 1e-6f + dB*dB));
                for (int r = 0; r < 4; ++r) fp[3 + r] = q_fp16(rec[r]*2 - 1);
                fp[7] = 0.0f;
            }
            CalTensor t0(hW, hH, 16);
            for (int hy = 0; hy < hH; ++hy) for (int hx = 0; hx < hW; ++hx) {
                float v[32];
                memcpy(v+0,  &feat[((size_t)(hy*2+0)*W + hx*2+0)*8], 32);
                memcpy(v+8,  &feat[((size_t)(hy*2+0)*W + hx*2+1)*8], 32);
                memcpy(v+16, &feat[((size_t)(hy*2+1)*W + hx*2+0)*8], 32);
                memcpy(v+24, &feat[((size_t)(hy*2+1)*W + hx*2+1)*8], 32);
                for (int oc = 0; oc < 16; ++oc) {
                    float a = m.pre_b[oc];
                    for (int ic = 0; ic < 32; ++ic) a += m.pre_w[oc][ic] * v[ic];
                    t0.ptr(hx, hy)[oc] = a;
                }
            }
            obsFp8(t0, ACT_PRE);
            CalTensor t1  = runBlk(t0,  m.p1,  ACT_P1_S1,  ACT_P1_H,  ACT_P1_OUT,  LS_P1_W1,  LS_P1_W2,  LS_P1_W3);
            CalTensor t2  = runBlk(t1,  m.p2,  ACT_P2_S1,  ACT_P2_H,  ACT_P2_OUT,  LS_P2_W1,  LS_P2_W2,  LS_P2_W3);
            accumLayerDn(t2, lstat[LS_P3_DN]);
            CalTensor t3  = cal_dn(t2,  m.p3_dn); obsFp8(t3, ACT_P3_OUT);
            CalTensor t4  = runBlk(t3,  m.p4,  ACT_P4_S1,  ACT_P4_H,  ACT_P4_OUT,  LS_P4_W1,  LS_P4_W2,  LS_P4_W3);
            CalTensor t5  = runBlk(t4,  m.p5,  ACT_P5_S1,  ACT_P5_H,  ACT_P5_OUT,  LS_P5_W1,  LS_P5_W2,  LS_P5_W3);
            accumLayerDn(t5, lstat[LS_P6_DN]);
            CalTensor t6  = cal_dn(t5,  m.p6_dn); obsFp8(t6, ACT_P6_OUT);
            CalTensor t7  = runBlk(t6,  m.p7,  ACT_P7_S1,  ACT_P7_H,  ACT_P7_OUT,  LS_P7_W1,  LS_P7_W2,  LS_P7_W3);
            CalTensor t8  = runBlk(t7,  m.p8,  ACT_P8_S1,  ACT_P8_H,  ACT_P8_OUT,  LS_P8_W1,  LS_P8_W2,  LS_P8_W3);
            CalTensor t9b = runBlk(t8,  m.p9,  ACT_P9_S1,  ACT_P9_H,  ACT_P9_OUT,  LS_P9_W1,  LS_P9_W2,  LS_P9_W3);
            CalTensor t9  = cal_up(t9b, t5, m.p9_up); obsFp8(t9, ACT_P9_UP);
            CalTensor t10 = runBlk(t9,  m.p10, ACT_P10_S1, ACT_P10_H, ACT_P10_OUT, LS_P10_W1, LS_P10_W2, LS_P10_W3);
            CalTensor t11b= runBlk(t10, m.p11, ACT_P11_S1, ACT_P11_H, ACT_P11_OUT, LS_P11_W1, LS_P11_W2, LS_P11_W3);
            CalTensor t11 = cal_up(t11b,t2, m.p11_up); obsFp8(t11, ACT_P11_UP);
            CalTensor t12 = runBlk(t11, m.p12, ACT_P12_S1, ACT_P12_H, ACT_P12_OUT, LS_P12_W1, LS_P12_W2, LS_P12_W3);
            CalTensor tpp = runBlk(t12, m.pp,  ACT_PP_S1,  ACT_PP_H,  ACT_PP_OUT,  -1, -1, -1);
            CalTensor ppO = cal_conv1x1(tpp, m.pp_w4, false);

            for (int hy = 0; hy < hH; ++hy) for (int hx = 0; hx < hW; ++hx) {
                const float* o = ppO.ptr(hx, hy);
                for (int sp = 0; sp < 4; ++sp) {
                    int ox = hx * 2 + (sp & 1), oy = hy * 2 + (sp >> 1);
                    const float* p = o + sp * 8;
                    for (int r = 0; r < 4; ++r) recState[((size_t)oy*W + ox)*4 + r] = q_fp16(1.0f / (1.0f + expf(-p[r])));
                    float rho = tanhf(p[4]), gx = 2.0f / (1.0f + expf(-p[5])), gy = 2.0f / (1.0f + expf(-p[6])), alpha = 1.0f / (1.0f + expf(-p[7]));
                    float gx2 = gx*gx*K_GAUSS_C, gy2 = gy*gy*K_GAUSS_C, cxy = 2*rho*gx*gy*K_GAUSS_C;
                    float cx = (ox + 0.5f)*invScX + (jx - 0.5f), cy = (oy + 0.5f)*invScY + (jy - 0.5f);
                    int ix = (int)nearbyintf(cx), iy = (int)nearbyintf(cy);
                    float sumC[3] = {0,0,0}, sumW = 0;
                    for (int ky = -1; ky <= 1; ++ky) {
                        int sy = std::min(std::max(iy + ky, 0), lrH - 1); float fy = ((iy + ky) - cy) * scY;
                        for (int kx = -1; kx <= 1; ++kx) {
                            int sx = std::min(std::max(ix + kx, 0), lrW - 1); float fx = ((ix + kx) - cx) * scX;
                            float w = exp2f((fy*cxy + fx*gx2)*fx + fy*fy*gy2);
                            for (int c = 0; c < 3; ++c) sumC[c] += cal_to_log(lrCol[((size_t)sy*lrW+sx)*3+c]) * w;
                            sumW += w;
                        }
                    }
                    for (int c = 0; c < 3; ++c)
                        histColor[((size_t)oy*W + ox)*3 + c] = q_fp16(reproj[((size_t)oy*W+ox)*3+c]*alpha + (1-alpha)*(sumC[c]/sumW));
                }
            }
        }
    }

    for (int i = 0; i < LS_COUNT; ++i) mirrorLayerH(lstat[i]);

    auto getS = [&](ActId id, int off = 0, int cnt = -1) {
        int n = (cnt > 0) ? cnt : st[id].C;
        std::vector<float> s(n);
        for (int c = 0; c < n; ++c) s[c] = st[id].getScale(off + c, hr);
        return s;
    };
    auto qBlk = [&](const BlockWeights& bw, ActId inId, ActId s1Id, ActId hId, ActId outId, int l1, int l2, int l3) {
        QuantBlock qb;
        auto inS_w1 = getS(inId, 0, bw.w1.IC);
        auto s1S    = getS(s1Id);
        qb.w1 = quantizeConv(bw.w1, inS_w1, false, &s1S, false, nullptr, nullptr, (l1 >= 0) ? &lstat[l1] : nullptr);

        auto inS_full = getS(inId);
        std::vector<float> w2InS = inS_full;
        for (int c = 0; c < bw.w1.OC; ++c) w2InS[c] = s1S[c];
        auto hS = getS(hId);
        qb.w2 = quantizeConv(bw.w2, w2InS, false, &hS, true, nullptr, nullptr, (l2 >= 0) ? &lstat[l2] : nullptr);

        auto outS = getS(outId);
        qb.w3 = quantizeConv(bw.w3, hS, true, &outS, false, &inS_full, nullptr, (l3 >= 0) ? &lstat[l3] : nullptr);
        return qb;
    };
    // FSR4- (:HW) runs 3x3 spatial convs at 2x horizontal stride. On Model B (1.5x/2.0x), full-width spatial
    // cross-tap GPTQ hurts horizontal high-frequency scenes (MoireHF/Checker), whereas 1x1 channel-only GPTQ (w2/w3)
    // transfers cleanly (+0.23 dB Q / +0.12 dB P). On Model A (3.0x UP), the 3x LR input is already horizontally
    // band-limited, so full GPTQ wins by +0.24 dB (+0.69 dB over Q3) on :HW as well!
    auto qBlkHw = [&](const QuantBlock& fullQb, const BlockWeights& bw, ActId inId, ActId s1Id) {
        if (isModelA) return fullQb;
        QuantBlock qb = fullQb;
        auto inS_w1 = getS(inId, 0, bw.w1.IC);
        auto s1S    = getS(s1Id);
        qb.w1 = quantizeConv(bw.w1, inS_w1, false, &s1S, false, nullptr, nullptr, nullptr);
        return qb;
    };

    NoExcuseModel nm{};
    memcpy(nm.pre_raw, m.pre_raw, 1024);
    memcpy(nm.pre_b, m.pre_b, 64);
    auto preS = getS(ACT_PRE);
    for (int c = 0; c < 16; ++c) nm.inv_s_pre[c] = 1.0f / preS[c];
    auto p12S = getS(ACT_P12_OUT);
    for (int c = 0; c < 16; ++c) nm.inv_s_p12[c] = 1.0f / p12S[c];

    nm.p1 = qBlk(m.p1, ACT_PRE, ACT_P1_S1, ACT_P1_H, ACT_P1_OUT, LS_P1_W1, LS_P1_W2, LS_P1_W3);
    nm.p2 = qBlk(m.p2, ACT_P1_OUT, ACT_P2_S1, ACT_P2_H, ACT_P2_OUT, LS_P2_W1, LS_P2_W2, LS_P2_W3);
    { auto inS = getS(ACT_P2_OUT), outS = getS(ACT_P3_OUT);
      nm.p3_dn    = quantizeConv(m.p3_dn, inS, false, &outS, false, nullptr, nullptr, &lstat[LS_P3_DN]);
      nm.p3_dn_hw = isModelA ? nm.p3_dn : quantizeConv(m.p3_dn, inS, false, &outS, false, nullptr, nullptr, nullptr); }
    nm.p4 = qBlk(m.p4, ACT_P3_OUT, ACT_P4_S1, ACT_P4_H, ACT_P4_OUT, LS_P4_W1, LS_P4_W2, LS_P4_W3);
    nm.p5 = qBlk(m.p5, ACT_P4_OUT, ACT_P5_S1, ACT_P5_H, ACT_P5_OUT, LS_P5_W1, LS_P5_W2, LS_P5_W3);
    { auto inS = getS(ACT_P5_OUT), outS = getS(ACT_P6_OUT);
      nm.p6_dn    = quantizeConv(m.p6_dn, inS, false, &outS, false, nullptr, nullptr, &lstat[LS_P6_DN]);
      nm.p6_dn_hw = isModelA ? nm.p6_dn : quantizeConv(m.p6_dn, inS, false, &outS, false, nullptr, nullptr, nullptr); }
    nm.p7 = qBlk(m.p7, ACT_P6_OUT, ACT_P7_S1, ACT_P7_H, ACT_P7_OUT, LS_P7_W1, LS_P7_W2, LS_P7_W3);
    nm.p8 = qBlk(m.p8, ACT_P7_OUT, ACT_P8_S1, ACT_P8_H, ACT_P8_OUT, LS_P8_W1, LS_P8_W2, LS_P8_W3);
    nm.p9 = qBlk(m.p9, ACT_P8_OUT, ACT_P9_S1, ACT_P9_H, ACT_P9_OUT, LS_P9_W1, LS_P9_W2, LS_P9_W3);
    { auto inS = getS(ACT_P9_OUT), skS = getS(ACT_P5_OUT), outS = getS(ACT_P9_UP); nm.p9_up = quantizeConv(m.p9_up, inS, false, &outS, false, &skS); }
    nm.p10 = qBlk(m.p10, ACT_P9_UP, ACT_P10_S1, ACT_P10_H, ACT_P10_OUT, LS_P10_W1, LS_P10_W2, LS_P10_W3);
    nm.p11 = qBlk(m.p11, ACT_P10_OUT, ACT_P11_S1, ACT_P11_H, ACT_P11_OUT, LS_P11_W1, LS_P11_W2, LS_P11_W3);
    { auto inS = getS(ACT_P11_OUT), skS = getS(ACT_P2_OUT), outS = getS(ACT_P11_UP); nm.p11_up = quantizeConv(m.p11_up, inS, false, &outS, false, &skS); }
    nm.p12 = qBlk(m.p12, ACT_P11_UP, ACT_P12_S1, ACT_P12_H, ACT_P12_OUT, LS_P12_W1, LS_P12_W2, LS_P12_W3);
    nm.p1_hw  = qBlkHw(nm.p1,  m.p1,  ACT_PRE,     ACT_P1_S1);
    nm.p2_hw  = qBlkHw(nm.p2,  m.p2,  ACT_P1_OUT,  ACT_P2_S1);
    nm.p4_hw  = qBlkHw(nm.p4,  m.p4,  ACT_P3_OUT,  ACT_P4_S1);
    nm.p5_hw  = qBlkHw(nm.p5,  m.p5,  ACT_P4_OUT,  ACT_P5_S1);
    nm.p7_hw  = qBlkHw(nm.p7,  m.p7,  ACT_P6_OUT,  ACT_P7_S1);
    nm.p8_hw  = qBlkHw(nm.p8,  m.p8,  ACT_P7_OUT,  ACT_P8_S1);
    nm.p9_hw  = qBlkHw(nm.p9,  m.p9,  ACT_P8_OUT,  ACT_P9_S1);
    nm.p10_hw = qBlkHw(nm.p10, m.p10, ACT_P9_UP,   ACT_P10_S1);
    nm.p11_hw = qBlkHw(nm.p11, m.p11, ACT_P10_OUT, ACT_P11_S1);
    nm.p12_hw = qBlkHw(nm.p12, m.p12, ACT_P11_UP,  ACT_P12_S1);
    nm.pp  = qBlk(m.pp,  ACT_P12_OUT, ACT_PP_S1, ACT_PP_H, ACT_PP_OUT, -1, -1, -1);
    {
        // Pre-fold exp2 constants: -1/ln(2) for sigmoid channels {0,1,2,3,5,6,7}, +2/ln(2) for tanh channel {4}!
        std::vector<float> lg(32, -1.4426950408889634f);
        for (int sp = 0; sp < 4; ++sp) lg[sp * 8 + 4] = +2.8853900817779268f;
        auto inS = getS(ACT_PP_OUT);
        nm.pp_w4 = quantizeConv(m.pp_w4, inS, false, nullptr, false, nullptr, &lg);
    }
    // Populate exact FP16 hybrid blocks for the 4 16ch passes (pass1, pass2, pass12, postpass)
    nm.p1_f16  = { m.p1,  getS(ACT_PRE),    getS(ACT_P1_OUT)  };
    nm.p2_f16  = { m.p2,  getS(ACT_P1_OUT), getS(ACT_P2_OUT)  };
    nm.p12_f16 = { m.p12, getS(ACT_P11_UP), getS(ACT_P12_OUT) };
    nm.pp_f16  = { m.pp,  getS(ACT_P12_OUT), {}               };
    nm.pp_w4_f16 = m.pp_w4;
    nm.s_pre  = getS(ACT_PRE);
    nm.s_p1_h = getS(ACT_P1_H);
    nm.s_p12  = getS(ACT_P12_OUT);
    nm.p1_flat = nm.p1;
    return nm;
}

// Dedicated clean forward-MV + bicubic-history Ridge fitter for Turbo Odd-frame PWLin [x0, ReLU(x0)] -> p12.
// Keeps Exact calibrateAndQuantize() 100% bit-identical while giving Turbo accurate warm-history temporal statistics!
static inline void fitTurboOddWeights(const FSR4ModelFP8& m, NoExcuseModel& nm, bool isModelA = false) {
    auto runBlkFp8 = [&](const CalTensor& in, const BlockWeights& bw) {
        CalTensor s1 = cal_conv3x3(in, bw.w1);
        for (float& v : s1.d) v = q_fp8(v);
        CalTensor w2In(in.W, in.H, in.C);
        int spC = bw.w1.OC;
        for (int y = 0; y < in.H; ++y) for (int x = 0; x < in.W; ++x) {
            float* d = w2In.ptr(x, y);
            memcpy(d, s1.ptr(x, y), spC * 4);
            if (in.C > spC) memcpy(d + spC, in.ptr(x, y) + spC, (in.C - spC) * 4);
        }
        CalTensor h = cal_conv1x1(w2In, bw.w2, true);
        for (float& v : h.d) v = q_fp8(v);
        CalTensor out = cal_conv1x1(h, bw.w3, false, &in);
        for (float& v : out.d) v = q_fp8(v);
        return out;
    };

    const int W = isModelA ? 192 : 160, H = isModelA ? 112 : 96;
    const int lrW = isModelA ? 64 : 107, lrH = isModelA ? 38 : 64;
    const int hW = W / 2, hH = H / 2;
    const float scX = (float)W / lrW, scY = (float)H / lrH, invScX = 1.0f / scX, invScY = 1.0f / scY;
    const float K_GAUSS_C = -3.26549339f;
    const float hxJ[4] = {0.0f, -0.25f, 0.25f, -0.125f}, hyJ[4] = {0.0f, 0.25f, -0.25f, 0.125f};
    const float panDx[4] = {2.0f, -3.0f, 5.0f, 1.5f}, panDy[4] = {1.0f, 1.5f, -2.0f, -1.0f};

    std::vector<double> oddA(33 * 33, 0.0), oddB(33 * 16, 0.0);
    std::vector<double> flatA(33 * 33, 0.0), flatB(33 * 16, 0.0);
    double oddW = 0.0, flatW = 0.0;

    // Specialist Disocclusion / Lighting-Flash / Moving-Occluder / Reset trainer:
    // Because PWLin is ONLY invoked when blkDiff > 0.18 (flashes, disocclusions, broken MVs),
    // we train it specifically on exact RDNA 4 FP8 U-Net responses to real disocclusions, independent
    // moving occluders, 5x-12x HDR flashes, dark-to-bright transitions, and reset frames (20x weight on blkDiff > 0.12).
    for (int sid = 0; sid < 4; ++sid) {
        std::vector<float> histColor((size_t)W * H * 3, 0.0f);
        std::vector<float> recState((size_t)W * H * 4, 0.0f);
        float vx = panDx[sid], vy = panDy[sid];
        for (int fr = 0; fr < 4; ++fr) {
            float jx = hxJ[fr], jy = hyJ[fr];
            float shX = fr * vx, shY = fr * vy;
            float fm = (fr == 2) ? ((sid == 0) ? 5.0f : (sid == 1) ? 0.15f : (sid == 2) ? 12.0f : 1.0f) : 1.0f;
            std::vector<float> lrCol((size_t)lrW * lrH * 3);
            for (int y = 0; y < lrH; ++y) for (int x = 0; x < lrW; ++x) {
                float u = (x + 0.5f - jx) / lrW + shX / W;
                float v = (y + 0.5f - jy) / lrH + shY / H;
                float r = 0, g = 0, b = 0;
                if (sid == 0) {
                    // Bright HDR + independent moving dark occluders (disocclusion!) + 5x flash on fr==2
                    r = (2.0f + 120.0f * expf(-((u - 0.5f)*(u - 0.5f) + (v - 0.5f)*(v - 0.5f)) * 30.0f)) * fm;
                    g = r * 0.9f; b = r * 0.8f;
                    float barX = 0.25f + 0.12f * fr;
                    if (fabsf(u - barX) < 0.05f || (((int)(u * 60.0f + fr * 3.0f) % 5 == 0) && v > 0.2f && v < 0.8f)) {
                        r = 0.002f; g = 0.002f; b = 0.003f;
                    }
                } else if (sid == 1) {
                    // Dark interior -> sudden darkening/brightening + independent bright moving strip
                    r = (0.01f + 0.04f * (0.5f + 0.5f * sinf(u * 40.0f + v * 30.0f))) * fm;
                    g = r * 0.95f; b = r * 1.1f;
                    float objY = 0.30f + 0.15f * fr;
                    if (fabsf(v - objY) < 0.06f && u > 0.15f && u < 0.85f) { r = 15.0f; g = 6.0f; b = 2.0f; }
                } else if (sid == 2) {
                    // High-contrast neon + checker + independent moving neon bar + 12x flash on fr==2
                    float chk = (sinf(u * 80.0f) * sinf(v * 60.0f) > 0.0f) ? 0.8f : 0.03f;
                    r = chk * fm; g = chk * 0.7f * fm; b = (0.1f + 0.5f * v) * fm;
                    if (fabsf(u - 0.5f - 0.08f * fr) < 0.04f) { r = 30.0f; g = 2.0f; b = 25.0f; }
                } else {
                    // Smooth sunset gradient + silhouette pole with mismatched MV on fr==2
                    r = 0.05f + 1.8f * powf(std::max(1.0f - v, 0.0f), 2.0f);
                    g = 0.03f + 0.8f * powf(std::max(1.0f - v, 0.0f), 2.5f);
                    b = 0.08f + 0.4f * v;
                    if (fabsf(u - 0.4f - 0.06f * fr) < 0.03f) { r = 0.002f; g = 0.003f; b = 0.002f; }
                }
                lrCol[((size_t)y * lrW + x) * 3 + 0] = std::max(r, 0.0f);
                lrCol[((size_t)y * lrW + x) * 3 + 1] = std::max(g, 0.0f);
                lrCol[((size_t)y * lrW + x) * 3 + 2] = std::max(b, 0.0f);
            }

            float mvSign = (sid == 3 && fr == 2) ? -1.0f : 1.0f;
            std::vector<float> reproj((size_t)W * H * 3), feat((size_t)W * H * 8, 0.0f);
            for (int py = 0; py < H; ++py) for (int px = 0; px < W; ++px) {
                float lrX = px * invScX + (invScX * 0.5f - 0.5f) + jx;
                float lrY = py * invScY + (invScY * 0.5f - 0.5f) + jy;
                int p0x = (int)floorf(lrX), p0y = (int)floorf(lrY), p1x = p0x + 1, p1y = p0y + 1;
                int c0x = std::min(std::max(p0x, 0), lrW - 1), c0y = std::min(std::max(p0y, 0), lrH - 1);
                int c1x = std::min(std::max(p1x, 0), lrW - 1), c1y = std::min(std::max(p1y, 0), lrH - 1);
                float dx0 = (p0x - lrX) * scX, dx1 = (p1x - lrX) * scX, dy0 = (p0y - lrY) * scY, dy1 = (p1y - lrY) * scY;
                float wx0 = exp2f(dx0*dx0*K_GAUSS_C), wx1 = exp2f(dx1*dx1*K_GAUSS_C);
                float wy0 = exp2f(dy0*dy0*K_GAUSS_C), wy1 = exp2f(dy1*dy1*K_GAUSS_C);
                float w00 = wy0*wx0, w10 = wy0*wx1, w01 = wy1*wx0, w11 = wy1*wx1;
                float wSum = w00 + w10 + w01 + w11, wMax = std::max(std::max(w00, w10), std::max(w01, w11));
                float cur[3];
                for (int c = 0; c < 3; ++c)
                    cur[c] = (w00*cal_to_log(lrCol[((size_t)c0y*lrW+c0x)*3+c]) + w10*cal_to_log(lrCol[((size_t)c0y*lrW+c1x)*3+c])
                            + w01*cal_to_log(lrCol[((size_t)c1y*lrW+c0x)*3+c]) + w11*cal_to_log(lrCol[((size_t)c1y*lrW+c1x)*3+c])) / wSum;
                float alpha = wMax * 0.1f, hist[3] = {cur[0], cur[1], cur[2]}, rec[4] = {0, 0, 0, 0};
                if (fr > 0) {
                    float rpx = px + mvSign * vx, rpy = py + mvSign * vy;
                    if (rpx >= 0 && rpx <= W - 1 && rpy >= 0 && rpy <= H - 1) {
                        float ix = floorf(rpx), iy = floorf(rpy), fx = rpx - ix, fy = rpy - iy;
                        float wx[4] = {((1-0.5f*fx)*fx-0.5f)*fx, (1.5f*fx-2.5f)*fx*fx+1, ((2-1.5f*fx)*fx+0.5f)*fx, (0.5f*fx-0.5f)*fx*fx};
                        float wy[4] = {((1-0.5f*fy)*fy-0.5f)*fy, (1.5f*fy-2.5f)*fy*fy+1, ((2-1.5f*fy)*fy+0.5f)*fy, (0.5f*fy-0.5f)*fy*fy};
                        hist[0] = hist[1] = hist[2] = 0.0f;
                        for (int b = 0; b < 4; ++b) {
                            int syy = std::min(std::max((int)iy + b - 1, 0), H - 1);
                            for (int a = 0; a < 4; ++a) {
                                int sxx = std::min(std::max((int)ix + a - 1, 0), W - 1);
                                float w = wx[a] * wy[b];
                                for (int c = 0; c < 3; ++c) hist[c] += histColor[((size_t)syy*W + sxx)*3 + c] * w;
                            }
                        }
                        cal_sample_bilin(recState, W, H, 4, rpx, rpy, rec);
                    } else hist[0] = hist[1] = hist[2] = 0.0f;
                    for (int c = 0; c < 3; ++c) hist[c] = std::max(hist[c], 0.0f) * (1.0f - alpha) + cur[c] * alpha;
                }
                for (int c = 0; c < 3; ++c) reproj[((size_t)py*W + px)*3 + c] = q_fp16(hist[c]);
                float yCur  = cur[0]*0.2126f + cur[1]*0.7152f + cur[2]*0.0722f;
                float yHist = hist[0]*0.2126f + hist[1]*0.7152f + hist[2]*0.0722f;
                float dB = ((cur[2] - yCur) - (hist[2] - yHist)) * 0.538909f;
                float dR = ((cur[0] - yCur) - (hist[0] - yHist)) * 0.635001f;
                float* fp = &feat[((size_t)py*W + px)*8];
                fp[0] = q_fp16(yCur*2 - 1); fp[1] = q_fp16(yHist*2 - 1); fp[2] = q_fp16(sqrtf(dR*dR + 1e-6f + dB*dB));
                for (int r = 0; r < 4; ++r) fp[3 + r] = q_fp16(rec[r]*2 - 1);
                fp[7] = 0.0f;
            }
            CalTensor t0(hW, hH, 16);
            for (int hy = 0; hy < hH; ++hy) for (int hx = 0; hx < hW; ++hx) {
                float v[32];
                memcpy(v+0,  &feat[((size_t)(hy*2+0)*W + hx*2+0)*8], 32);
                memcpy(v+8,  &feat[((size_t)(hy*2+0)*W + hx*2+1)*8], 32);
                memcpy(v+16, &feat[((size_t)(hy*2+1)*W + hx*2+0)*8], 32);
                memcpy(v+24, &feat[((size_t)(hy*2+1)*W + hx*2+1)*8], 32);
                for (int oc = 0; oc < 16; ++oc) {
                    float a = m.pre_b[oc];
                    for (int ic = 0; ic < 32; ++ic) a += m.pre_w[oc][ic] * v[ic];
                    t0.ptr(hx, hy)[oc] = a;
                }
            }
            CalTensor t0q = t0;
            for (float& v : t0q.d) v = q_fp8(v);
            // Capture pass1 ReLU hidden features h1 (32 ch) for Zero-Sawtooth Flat 3-Pass FSR4- bridge!
            CalTensor p1_s1 = cal_conv3x3(t0q, m.p1.w1); for (float& v : p1_s1.d) v = q_fp8(v);
            CalTensor p1_h1 = cal_conv1x1(p1_s1, m.p1.w2, true); for (float& v : p1_h1.d) v = q_fp8(v);
            CalTensor t1    = cal_conv1x1(p1_h1, m.p1.w3, false, &t0q); for (float& v : t1.d) v = q_fp8(v);
            CalTensor t2  = runBlkFp8(t1,  m.p2);
            CalTensor t3  = cal_dn(t2,  m.p3_dn); for (float& v : t3.d) v = q_fp8(v);
            CalTensor t4  = runBlkFp8(t3,  m.p4);
            CalTensor t5  = runBlkFp8(t4,  m.p5);
            CalTensor t6  = cal_dn(t5,  m.p6_dn); for (float& v : t6.d) v = q_fp8(v);
            CalTensor t7  = runBlkFp8(t6,  m.p7);
            CalTensor t8  = runBlkFp8(t7,  m.p8);
            CalTensor t9b = runBlkFp8(t8,  m.p9);
            CalTensor t9  = cal_up(t9b, t5, m.p9_up); for (float& v : t9.d) v = q_fp8(v);
            CalTensor t10 = runBlkFp8(t9,  m.p10);
            CalTensor t11b= runBlkFp8(t10, m.p11);
            CalTensor t11 = cal_up(t11b,t2, m.p11_up); for (float& v : t11.d) v = q_fp8(v);
            CalTensor t12 = runBlkFp8(t11, m.p12);
            for (int hy = 0; hy < hH; ++hy) for (int hx = 0; hx < hW; ++hx) {
                const float* f00 = &feat[((size_t)(hy*2+0)*W + hx*2+0)*8];
                const float* f10 = &feat[((size_t)(hy*2+0)*W + hx*2+1)*8];
                const float* f01 = &feat[((size_t)(hy*2+1)*W + hx*2+0)*8];
                const float* f11 = &feat[((size_t)(hy*2+1)*W + hx*2+1)*8];
                float mLuma = fabsf((f00[0]-f00[1]) + (f10[0]-f10[1]) + (f01[0]-f01[1]) + (f11[0]-f11[1])) * 0.125f;
                float mChr  = (f00[2] + f10[2] + f01[2] + f11[2]) * 0.25f;
                float bd    = mLuma + mChr * 0.35f;
                double wt   = (bd > 0.12f) ? 20.0 : (fr == 0 ? 1.0 : 0.15);
                const float* x0p  = t0.ptr(hx, hy);
                const float* x0qp = t0q.ptr(hx, hy);
                const float* h1p  = p1_h1.ptr(hx, hy);
                const float* p12p = t12.ptr(hx, hy);
                double fv[33];
                for (int c = 0; c < 16; ++c) { fv[c] = x0p[c]; fv[16 + c] = (x0p[c] > 0.0f) ? x0p[c] : 0.0; }
                fv[32] = 1.0;
                for (int i = 0; i < 33; ++i) {
                    double fi = wt * fv[i];
                    for (int j = 0; j <= i; ++j) oddA[i * 33 + j] += fi * fv[j];
                    for (int oc = 0; oc < 16; ++oc) oddB[i * 16 + oc] += fi * p12p[oc];
                }
                oddW += wt;

                // Flat 3-Pass FSR4- bridge: h1(32) -> (p12 - x0) with exact +1.0*x0 HDR-linear skip!
                // Balanced weights: every pixel matters (1.0), disocclusion/flash/reset emphasized (4.0).
                double fwt = (bd > 0.12f || fr == 0) ? 4.0 : 1.0;
                double fh[33];
                for (int k = 0; k < 32; ++k) fh[k] = h1p[k];
                fh[32] = 1.0;
                for (int i = 0; i < 33; ++i) {
                    double fi = fwt * fh[i];
                    for (int j = 0; j <= i; ++j) flatA[i * 33 + j] += fi * fh[j];
                    for (int oc = 0; oc < 16; ++oc) flatB[i * 16 + oc] += fi * (double(p12p[oc]) - double(x0qp[oc]));
                }
                flatW += fwt;
            }
            CalTensor tpp = runBlkFp8(t12, m.pp);
            CalTensor ppO = cal_conv1x1(tpp, m.pp_w4, false);
            for (int hy = 0; hy < hH; ++hy) for (int hx = 0; hx < hW; ++hx) {
                const float* o = ppO.ptr(hx, hy);
                for (int sp = 0; sp < 4; ++sp) {
                    int ox = hx * 2 + (sp & 1), oy = hy * 2 + (sp >> 1);
                    const float* p = o + sp * 8;
                    for (int r = 0; r < 4; ++r) recState[((size_t)oy*W + ox)*4 + r] = q_fp16(1.0f / (1.0f + expf(-p[r])));
                    float rho = tanhf(p[4]), gx = 2.0f / (1.0f + expf(-p[5])), gy = 2.0f / (1.0f + expf(-p[6])), alpha = 1.0f / (1.0f + expf(-p[7]));
                    float gx2 = gx*gx*K_GAUSS_C, gy2 = gy*gy*K_GAUSS_C, cxy = 2*rho*gx*gy*K_GAUSS_C;
                    float cx = (ox + 0.5f)*invScX + (jx - 0.5f), cy = (oy + 0.5f)*invScY + (jy - 0.5f);
                    int ix = (int)nearbyintf(cx), iy = (int)nearbyintf(cy);
                    float sumC[3] = {0,0,0}, sumW = 0;
                    for (int ky = -1; ky <= 1; ++ky) {
                        int sy = std::min(std::max(iy + ky, 0), lrH - 1); float fy = ((iy + ky) - cy) * scY;
                        for (int kx = -1; kx <= 1; ++kx) {
                            int sx = std::min(std::max(ix + kx, 0), lrW - 1); float fx = ((ix + kx) - cx) * scX;
                            float w = exp2f((fy*cxy + fx*gx2)*fx + fy*fy*gy2);
                            for (int c = 0; c < 3; ++c) sumC[c] += cal_to_log(lrCol[((size_t)sy*lrW+sx)*3+c]) * w;
                            sumW += w;
                        }
                    }
                    for (int c = 0; c < 3; ++c)
                        histColor[((size_t)oy*W + ox)*3 + c] = q_fp16(reproj[((size_t)oy*W+ox)*3+c]*alpha + (1-alpha)*(sumC[c]/sumW));
                }
            }
        }
    }
    double ridge = std::max(0.1, oddW * 2e-5);
    for (int i = 0; i < 33; ++i) {
        for (int j = i + 1; j < 33; ++j) oddA[i * 33 + j] = oddA[j * 33 + i];
        oddA[i * 33 + i] += ridge;
    }
    if (solveSpdSmall(33, 16, oddA, oddB)) {
        for (int oc = 0; oc < 16; ++oc) {
            for (int ic = 0; ic < 32; ++ic) nm.odd_pw_w[oc][ic] = (float)oddB[ic * 16 + oc];
            nm.odd_pw_b[oc] = (float)oddB[32 * 16 + oc];
        }
    }

    // Solve & quantize Flat 3-Pass FSR4- W3_flat (h1[32] -> p12 - x0, + exact x0 skip, quantized to s_p12!)
    double fRidge = std::max(1.0, flatW * 2.5e-4);
    for (int i = 0; i < 33; ++i) {
        for (int j = i + 1; j < 33; ++j) flatA[i * 33 + j] = flatA[j * 33 + i];
        flatA[i * 33 + i] += (i < 32) ? fRidge : 1e-6;
    }
    nm.p1_flat = nm.p1;
    if (solveSpdSmall(33, 16, flatA, flatB)) {
        ConvWeights w3Flat = m.p1.w3;
        for (int oc = 0; oc < 16; ++oc) {
            for (int ic = 0; ic < 32; ++ic) w3Flat.w[(size_t)oc * 32 + ic] = (float)flatB[ic * 16 + oc];
            w3Flat.b[oc] = (float)flatB[32 * 16 + oc];
        }
        nm.p1_flat.w3 = quantizeConv(w3Flat, nm.s_p1_h, true, &nm.s_p12, false, &nm.s_pre);
    }
}

// ============================================================================
// 4. Lightweight Stock DXIL Metadata Parsers (Layout / Flags ONLY, Zero Weights!)
// ============================================================================
struct PassLayout {
    std::string entryName;
    uint32_t inBase0 = 0, inBase1 = 0, outBase0 = 0, outBase1 = 0;
    uint32_t rowStride = 30752, sliceStride = 8342464;
    uint32_t maxX = 1919, maxY = 1079, cbIdx = 2;
    bool useInputExposure = false, isNonLinear = false;
    bool is2d8x4 = false; // Navi2 (RDNA 2) pass11 uses NumThreads=(8,4,1)
    int colorSpace = 0; // 0=linear log, 1=non-linear passthrough, 2=sRGB, 3=PQ
};

static inline bool parseStockLayout(const std::string& llPath, PassLayout& pl) {
    std::ifstream in(llPath);
    if (!in) return false;
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);

    bool hasInputExp = false, hasAutoExp = false, has150 = false, hasSrgb = false, hasPq = false;
    bool foundMaxX = false, foundMaxY = false;
    for (auto& l : lines) {
        if (pl.entryName.empty()) {
            auto pos = l.find("EntryFunctionName: ");
            if (pos != std::string::npos) {
                pl.entryName = l.substr(pos + 19);
                while (!pl.entryName.empty() && (pl.entryName.back()=='\r'||pl.entryName.back()=='\n'||pl.entryName.back()==' '))
                    pl.entryName.pop_back();
            }
        }
        if (l.find("NumThreads=(8,4,1)") != std::string::npos) pl.is2d8x4 = true;
        if (l.find("r_input_exposure") != std::string::npos) hasInputExp = true;
        if (l.find("r_auto_exposure_texture") != std::string::npos) hasAutoExp = true;
        if (l.find("1.500000e+02") != std::string::npos) has150 = true;
        if (l.find("0x3FAC28F5C0000000") != std::string::npos) hasSrgb = true;
        if (l.find("7.884375e+01") != std::string::npos) hasPq = true;
        if (l.find("cbufferLoadLegacy.i32") != std::string::npos) {
            size_t p = l.rfind(", i32 ");
            if (p != std::string::npos) pl.cbIdx = (uint32_t)strtoul(l.c_str() + p + 6, nullptr, 10);
        }
        // Works for both Navi3 (%5/%6) and Navi2 (%3/%4 or %4/%5) spatial bounds checks!
        if (!foundMaxY) {
            size_t pu = l.find("icmp ugt i32 %");
            if (pu != std::string::npos) {
                size_t cm = l.find(", ", pu);
                if (cm != std::string::npos) {
                    uint32_t v = (uint32_t)strtoul(l.c_str() + cm + 2, nullptr, 10);
                    if (v >= 63u && v <= 4096u) {
                        if (!foundMaxX) { pl.maxX = v; foundMaxX = true; }
                        else            { pl.maxY = v; foundMaxY = true; }
                    }
                }
            }
        }
    }
    pl.useInputExposure = hasInputExp;
    if (hasPq)        { pl.colorSpace = 3; pl.isNonLinear = false; }
    else if (hasSrgb) { pl.colorSpace = 2; pl.isNonLinear = false; }
    else if (!has150) { pl.colorSpace = 1; pl.isNonLinear = true;  }
    else              { pl.colorSpace = 0; pl.isNonLinear = false; }

    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find("UMad(a,b,c)") != std::string::npos) {
            size_t p = lines[i].find("i32 49, i32 ");
            if (p != std::string::npos) {
                uint32_t st = (uint32_t)strtoul(lines[i].c_str() + p + 12, nullptr, 10);
                if (st >= 3000u && st <= 131072u) {
                    pl.rowStride = st;
                    if (i + 1 < lines.size()) {
                        size_t p2 = lines[i+1].find("add i32 %");
                        if (p2 != std::string::npos) {
                            size_t c = lines[i+1].find(", ", p2);
                            if (c != std::string::npos) {
                                uint32_t v = (uint32_t)strtoul(lines[i+1].c_str() + c + 2, nullptr, 10);
                                if (v >= 1000000u) pl.inBase0 = v;
                            }
                        }
                    }
                    break;
                }
            }
        }
    }
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find("rawBufferStore.i32") != std::string::npos) {
            for (size_t j = (i > 12 ? i - 12 : 0); j < i; ++j) {
                if (lines[j].find("UMad(a,b,c)") != std::string::npos) {
                    size_t p = lines[j].find("i32 49, i32 ");
                    if (p != std::string::npos) {
                        uint32_t ss = (uint32_t)strtoul(lines[j].c_str() + p + 12, nullptr, 10);
                        if (ss >= 500000u) pl.sliceStride = ss;
                    }
                }
                size_t pa = lines[j].find("= add i32 %");
                if (pa != std::string::npos) {
                    size_t c = lines[j].find(", ", pa);
                    if (c != std::string::npos) {
                        uint32_t v = (uint32_t)strtoul(lines[j].c_str() + c + 2, nullptr, 10);
                        if (v >= 1000000u) pl.outBase0 = v;
                    }
                }
            }
            break;
        }
    }
    pl.inBase1 = pl.inBase0 + pl.sliceStride;
    pl.outBase1 = pl.outBase0 + pl.sliceStride;
    return !pl.entryName.empty();
}

static inline bool writeTextFile(const std::string& path, const std::string& txt) {
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    out.write(txt.data(), txt.size());
    return (bool)out;
}

// ============================================================================
// 5. PASS 0: PREPASS (Wave64 + 4 KB LDS + FP8 Model's FP16 pre_w & Per-Channel inv_s_pre)
// ============================================================================
static inline bool generatePrepassHLSL(const NoExcuseModel& nm, const std::string& templatePath, const std::string& outPath, bool halfWidth = false) {
    // Reads release_pkg/shaders/prepass_opt.hlsl and replaces the final InitializerBuffer + * 64.0f block
    // with our FP8 model's exact FP16 weights, FP32 biases, and per-channel inv_s_pre!
    // When halfWidth=true (FSR4- Flat Half-Width Full 12-Pass U-Net), performs a Wave64 register-shuffle 2x1 AvgPool
    // and stores (hwW2, H2) into ScratchBuffer[0..7] for all 12 downstream U-Net passes!
    std::ifstream in(templatePath);
    if (!in) return false;
    std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    // Build constant arrays for PRE_W[64] (exact raw FP16 pairs), PRE_B[4], INV_S_PRE[4]
    std::ostringstream hdr;
    hdr << "// NoExcuse-SR FP8-Derived Prepass" << (halfWidth ? " [FSR4- HALF-WIDTH 2x1 AVGPOOL]\n" : " (Per-Channel Symmetric INT8 Output)\n");
    std::vector<uint32_t> preU4(64 * 4);
    memcpy(preU4.data(), nm.pre_raw, 1024);
    emitConstU4Array(hdr, "NE_PRE_W", preU4);
    std::vector<float> pb(nm.pre_b, nm.pre_b + 16), iv(nm.inv_s_pre, nm.inv_s_pre + 16);
    emitConstF4Array(hdr, "NE_PRE_B", pb);
    emitConstF4Array(hdr, "NE_INV_S_PRE", iv);

    // Insert constants right before `groupshared uint4 sF`
    size_t insPos = src.find("groupshared uint4 sF");
    if (insPos == std::string::npos) return false;
    src.insert(insPos, hdr.str());

    if (!halfWidth) {
        size_t bStart = src.find("float4 bias0 = asfloat(InitializerBuffer.Load4(1024u));");
        size_t bEnd   = src.find("uint outX    = (gid.x << 3u) | qx;");
        if (bStart == std::string::npos || bEnd == std::string::npos || bEnd <= bStart) return false;
        std::string repl = R"HLSL(float4 bias0 = NE_PRE_B[0];
        float4 bias1 = NE_PRE_B[1];
        float4 bias2 = NE_PRE_B[2];
        float4 bias3 = NE_PRE_B[3];

        float acc[16];
        [unroll]
        for (uint oc = 0u; oc < 16u; ++oc)
        {
            uint4 w00 = NE_PRE_W[oc * 2u + 0u];
            uint4 w10 = NE_PRE_W[oc * 2u + 1u];
            uint4 w01 = NE_PRE_W[32u + oc * 2u + 0u];
            uint4 w11 = NE_PRE_W[32u + oc * 2u + 1u];

            float s00 = dot2add(UnpackHalf2(w00.x), a0, 0.0f);
            s00 = dot2add(UnpackHalf2(w00.y), a1, s00);
            s00 = dot2add(UnpackHalf2(w00.z), a2, s00);
            s00 = dot2add(UnpackHalf2(w00.w), a3, s00);

            float s10 = dot2add(UnpackHalf2(w10.x), b0, 0.0f);
            s10 = dot2add(UnpackHalf2(w10.y), b1, s10);
            s10 = dot2add(UnpackHalf2(w10.z), b2, s10);
            s10 = dot2add(UnpackHalf2(w10.w), b3, s10);

            float s01 = dot2add(UnpackHalf2(w01.x), c0, 0.0f);
            s01 = dot2add(UnpackHalf2(w01.y), c1, s01);
            s01 = dot2add(UnpackHalf2(w01.z), c2, s01);
            s01 = dot2add(UnpackHalf2(w01.w), c3, s01);

            float s11 = dot2add(UnpackHalf2(w11.x), d0, 0.0f);
            s11 = dot2add(UnpackHalf2(w11.y), d1, s11);
            s11 = dot2add(UnpackHalf2(w11.z), d2, s11);
            s11 = dot2add(UnpackHalf2(w11.w), d3, s11);

            acc[oc] = (s00 + s10) + (s01 + s11);
        }

        uint4 packed;
        packed.x = uint(pack_clamp_s8(int4(round((float4(acc[0],  acc[1],  acc[2],  acc[3])  + bias0) * NE_INV_S_PRE[0]))));
        packed.y = uint(pack_clamp_s8(int4(round((float4(acc[4],  acc[5],  acc[6],  acc[7])  + bias1) * NE_INV_S_PRE[1]))));
        packed.z = uint(pack_clamp_s8(int4(round((float4(acc[8],  acc[9],  acc[10], acc[11]) + bias2) * NE_INV_S_PRE[2]))));
        packed.w = uint(pack_clamp_s8(int4(round((float4(acc[12], acc[13], acc[14], acc[15]) + bias3) * NE_INV_S_PRE[3]))));

        )HLSL";
        src.replace(bStart, bEnd - bStart, repl);
        return writeTextFile(outPath, src);
    }

    size_t hwStart = src.find("if (gtid < 64u)");
    size_t hwEnd   = src.find("#ifdef TURBO_ODD_WARP", hwStart);
    if (hwEnd != std::string::npos) {
        hwEnd = src.find("#endif", hwEnd);
        if (hwEnd != std::string::npos) hwEnd += 6;
    }
    if (hwStart == std::string::npos || hwEnd == std::string::npos || hwEnd <= hwStart) return false;
    std::string hwRepl = R"HLSL(if (gtid < 32u)
    {
        uint qx2   = (gtid & 3u) << 1u;
        uint qy    = gtid >> 2u;
        uint halfW = width >> 1u;
        uint halfH = height >> 1u;
        uint outX  = (gid.x << 3u) | qx2;
        uint outY0 = (gid.y << 3u) | qy;
        if ((gid.x | gid.y | gtid) == 0u) {
            ScratchBuffer.Store2(0u, uint2((halfW + 1u) >> 1u, halfH));
        }
        if (outX >= halfW || outY0 >= halfH)
            return;

        uint q0Idx = gtid << 1u;
        uint q1Idx = q0Idx | 1u;
        bool peerV = ((outX | 1u) < halfW);

        uint4 p00 = sF[0][q0Idx], p10 = sF[1][q0Idx], p01 = sF[2][q0Idx], p11 = sF[3][q0Idx];
        half2 a0 = UnpackHalf2(p00.x), a1 = UnpackHalf2(p00.y), a2 = UnpackHalf2(p00.z), a3 = UnpackHalf2(p00.w);
        half2 b0 = UnpackHalf2(p10.x), b1 = UnpackHalf2(p10.y), b2 = UnpackHalf2(p10.z), b3 = UnpackHalf2(p10.w);
        half2 c0 = UnpackHalf2(p01.x), c1 = UnpackHalf2(p01.y), c2 = UnpackHalf2(p01.z), c3 = UnpackHalf2(p01.w);
        half2 d0 = UnpackHalf2(p11.x), d1 = UnpackHalf2(p11.y), d2 = UnpackHalf2(p11.z), d3 = UnpackHalf2(p11.w);

        if (peerV)
        {
            uint4 r00 = sF[0][q1Idx], r10 = sF[1][q1Idx], r01 = sF[2][q1Idx], r11 = sF[3][q1Idx];
            a0 = (a0 + UnpackHalf2(r00.x)) * half(0.5h); a1 = (a1 + UnpackHalf2(r00.y)) * half(0.5h);
            a2 = (a2 + UnpackHalf2(r00.z)) * half(0.5h); a3 = (a3 + UnpackHalf2(r00.w)) * half(0.5h);
            b0 = (b0 + UnpackHalf2(r10.x)) * half(0.5h); b1 = (b1 + UnpackHalf2(r10.y)) * half(0.5h);
            b2 = (b2 + UnpackHalf2(r10.z)) * half(0.5h); b3 = (b3 + UnpackHalf2(r10.w)) * half(0.5h);
            c0 = (c0 + UnpackHalf2(r01.x)) * half(0.5h); c1 = (c1 + UnpackHalf2(r01.y)) * half(0.5h);
            c2 = (c2 + UnpackHalf2(r01.z)) * half(0.5h); c3 = (c3 + UnpackHalf2(r01.w)) * half(0.5h);
            d0 = (d0 + UnpackHalf2(r11.x)) * half(0.5h); d1 = (d1 + UnpackHalf2(r11.y)) * half(0.5h);
            d2 = (d2 + UnpackHalf2(r11.z)) * half(0.5h); d3 = (d3 + UnpackHalf2(r11.w)) * half(0.5h);
        }

        float acc[16];
        [unroll]
        for (uint oc = 0u; oc < 16u; ++oc)
        {
            uint4 w00 = NE_PRE_W[oc * 2u + 0u];
            uint4 w10 = NE_PRE_W[oc * 2u + 1u];
            uint4 w01 = NE_PRE_W[32u + oc * 2u + 0u];
            uint4 w11 = NE_PRE_W[32u + oc * 2u + 1u];

            float s00 = dot2add(UnpackHalf2(w00.x), a0, 0.0f);
            s00 = dot2add(UnpackHalf2(w00.y), a1, s00);
            s00 = dot2add(UnpackHalf2(w00.z), a2, s00);
            s00 = dot2add(UnpackHalf2(w00.w), a3, s00);

            float s10 = dot2add(UnpackHalf2(w10.x), b0, 0.0f);
            s10 = dot2add(UnpackHalf2(w10.y), b1, s10);
            s10 = dot2add(UnpackHalf2(w10.z), b2, s10);
            s10 = dot2add(UnpackHalf2(w10.w), b3, s10);

            float s01 = dot2add(UnpackHalf2(w01.x), c0, 0.0f);
            s01 = dot2add(UnpackHalf2(w01.y), c1, s01);
            s01 = dot2add(UnpackHalf2(w01.z), c2, s01);
            s01 = dot2add(UnpackHalf2(w01.w), c3, s01);

            float s11 = dot2add(UnpackHalf2(w11.x), d0, 0.0f);
            s11 = dot2add(UnpackHalf2(w11.y), d1, s11);
            s11 = dot2add(UnpackHalf2(w11.z), d2, s11);
            s11 = dot2add(UnpackHalf2(w11.w), d3, s11);

            acc[oc] = (s00 + s10) + (s01 + s11);
        }

        uint4 packed;
        packed.x = uint(pack_clamp_s8(int4(round((float4(acc[0],  acc[1],  acc[2],  acc[3])  + NE_PRE_B[0]) * NE_INV_S_PRE[0]))));
        packed.y = uint(pack_clamp_s8(int4(round((float4(acc[4],  acc[5],  acc[6],  acc[7])  + NE_PRE_B[1]) * NE_INV_S_PRE[1]))));
        packed.z = uint(pack_clamp_s8(int4(round((float4(acc[8],  acc[9],  acc[10], acc[11]) + NE_PRE_B[2]) * NE_INV_S_PRE[2]))));
        packed.w = uint(pack_clamp_s8(int4(round((float4(acc[12], acc[13], acc[14], acc[15]) + NE_PRE_B[3]) * NE_INV_S_PRE[3]))));

        uint hwX     = outX >> 1u;
        uint outAddr = (outY0 + 1u) * STRIDE16 + (hwX << 4u) + 16u;
        ScratchBuffer.Store4(outAddr, packed);)HLSL";
    src.replace(hwStart, hwEnd - hwStart, hwRepl);
    return writeTextFile(outPath, src);
}

// FSR4- Lite (Quarter 2x2 isotropic avg-pool) Prepass: writes (qW, qH) into ScratchBuffer[0..7]
static inline bool generatePrepassQtrHLSL(const NoExcuseModel& nm, const std::string& templatePath, const std::string& outPath) {
    if (!generatePrepassHLSL(nm, templatePath, outPath, false)) return false;
    std::string src;
    { std::ifstream f(outPath); if (!f) return false; src.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()); }
    size_t bStart = src.find("if (gtid < 64u)");
    size_t bEnd   = src.find("#ifdef TURBO_ODD_WARP", bStart);
    if (bEnd != std::string::npos) {
        bEnd = src.find("#endif", bEnd);
        if (bEnd != std::string::npos) bEnd += 6;
    }
    if (bStart == std::string::npos || bEnd == std::string::npos || bEnd <= bStart) return false;
    std::string qtrRepl = R"HLSL(if (gtid < 16u)
    {
        uint qx2   = (gtid & 3u) << 1u;
        uint qy2   = (gtid >> 2u) << 1u;
        uint halfW = width >> 1u;
        uint halfH = height >> 1u;
        uint qW    = (halfW + 1u) >> 1u;
        uint qH    = (halfH + 1u) >> 1u;
        uint outX  = (gid.x << 3u) | qx2;
        uint outY  = (gid.y << 3u) | qy2;
        if ((gid.x | gid.y | gtid) == 0u) {
            ScratchBuffer.Store2(0u, uint2(qW, qH));
        }
        if (outX >= halfW || outY >= halfH)
            return;

        uint i00 = (qy2 << 3u) | qx2;
        uint i10 = i00 | 1u;
        uint i01 = i00 | 8u;
        uint i11 = i00 | 9u;
        bool okX = (outX + 1u) < halfW;
        bool okY = (outY + 1u) < halfH;

        uint4 p0 = sF[0][i00], p1 = sF[1][i00], p2 = sF[2][i00], p3 = sF[3][i00];
        half2 a0 = UnpackHalf2(p0.x), a1 = UnpackHalf2(p0.y), a2 = UnpackHalf2(p0.z), a3 = UnpackHalf2(p0.w);
        half2 b0 = UnpackHalf2(p1.x), b1 = UnpackHalf2(p1.y), b2 = UnpackHalf2(p1.z), b3 = UnpackHalf2(p1.w);
        half2 c0 = UnpackHalf2(p2.x), c1 = UnpackHalf2(p2.y), c2 = UnpackHalf2(p2.z), c3 = UnpackHalf2(p2.w);
        half2 d0 = UnpackHalf2(p3.x), d1 = UnpackHalf2(p3.y), d2 = UnpackHalf2(p3.z), d3 = UnpackHalf2(p3.w);

        if (okX && okY)
        {
            {
                uint4 q0 = sF[0][i10], q1 = sF[1][i10], q2 = sF[2][i10], q3 = sF[3][i10];
                a0 += UnpackHalf2(q0.x); a1 += UnpackHalf2(q0.y); a2 += UnpackHalf2(q0.z); a3 += UnpackHalf2(q0.w);
                b0 += UnpackHalf2(q1.x); b1 += UnpackHalf2(q1.y); b2 += UnpackHalf2(q1.z); b3 += UnpackHalf2(q1.w);
                c0 += UnpackHalf2(q2.x); c1 += UnpackHalf2(q2.y); c2 += UnpackHalf2(q2.z); c3 += UnpackHalf2(q2.w);
                d0 += UnpackHalf2(q3.x); d1 += UnpackHalf2(q3.y); d2 += UnpackHalf2(q3.z); d3 += UnpackHalf2(q3.w);
            }
            {
                uint4 r0 = sF[0][i01], r1 = sF[1][i01], r2 = sF[2][i01], r3 = sF[3][i01];
                a0 += UnpackHalf2(r0.x); a1 += UnpackHalf2(r0.y); a2 += UnpackHalf2(r0.z); a3 += UnpackHalf2(r0.w);
                b0 += UnpackHalf2(r1.x); b1 += UnpackHalf2(r1.y); b2 += UnpackHalf2(r1.z); b3 += UnpackHalf2(r1.w);
                c0 += UnpackHalf2(r2.x); c1 += UnpackHalf2(r2.y); c2 += UnpackHalf2(r2.z); c3 += UnpackHalf2(r2.w);
                d0 += UnpackHalf2(r3.x); d1 += UnpackHalf2(r3.y); d2 += UnpackHalf2(r3.z); d3 += UnpackHalf2(r3.w);
            }
            {
                uint4 t0 = sF[0][i11], t1 = sF[1][i11], t2 = sF[2][i11], t3 = sF[3][i11];
                a0 = (a0 + UnpackHalf2(t0.x)) * half(0.25h); a1 = (a1 + UnpackHalf2(t0.y)) * half(0.25h);
                a2 = (a2 + UnpackHalf2(t0.z)) * half(0.25h); a3 = (a3 + UnpackHalf2(t0.w)) * half(0.25h);
                b0 = (b0 + UnpackHalf2(t1.x)) * half(0.25h); b1 = (b1 + UnpackHalf2(t1.y)) * half(0.25h);
                b2 = (b2 + UnpackHalf2(t1.z)) * half(0.25h); b3 = (b3 + UnpackHalf2(t1.w)) * half(0.25h);
                c0 = (c0 + UnpackHalf2(t2.x)) * half(0.25h); c1 = (c1 + UnpackHalf2(t2.y)) * half(0.25h);
                c2 = (c2 + UnpackHalf2(t2.z)) * half(0.25h); c3 = (c3 + UnpackHalf2(t2.w)) * half(0.25h);
                d0 = (d0 + UnpackHalf2(t3.x)) * half(0.25h); d1 = (d1 + UnpackHalf2(t3.y)) * half(0.25h);
                d2 = (d2 + UnpackHalf2(t3.z)) * half(0.25h); d3 = (d3 + UnpackHalf2(t3.w)) * half(0.25h);
            }
        }

        float acc[16];
        [unroll]
        for (uint oc = 0u; oc < 16u; ++oc)
        {
            uint4 w00 = NE_PRE_W[oc * 2u + 0u];
            uint4 w10 = NE_PRE_W[oc * 2u + 1u];
            uint4 w01 = NE_PRE_W[32u + oc * 2u + 0u];
            uint4 w11 = NE_PRE_W[32u + oc * 2u + 1u];

            float s00 = dot2add(UnpackHalf2(w00.x), a0, 0.0f);
            s00 = dot2add(UnpackHalf2(w00.y), a1, s00);
            s00 = dot2add(UnpackHalf2(w00.z), a2, s00);
            s00 = dot2add(UnpackHalf2(w00.w), a3, s00);

            float s10 = dot2add(UnpackHalf2(w10.x), b0, 0.0f);
            s10 = dot2add(UnpackHalf2(w10.y), b1, s10);
            s10 = dot2add(UnpackHalf2(w10.z), b2, s10);
            s10 = dot2add(UnpackHalf2(w10.w), b3, s10);

            float s01 = dot2add(UnpackHalf2(w01.x), c0, 0.0f);
            s01 = dot2add(UnpackHalf2(w01.y), c1, s01);
            s01 = dot2add(UnpackHalf2(w01.z), c2, s01);
            s01 = dot2add(UnpackHalf2(w01.w), c3, s01);

            float s11 = dot2add(UnpackHalf2(w11.x), d0, 0.0f);
            s11 = dot2add(UnpackHalf2(w11.y), d1, s11);
            s11 = dot2add(UnpackHalf2(w11.z), d2, s11);
            s11 = dot2add(UnpackHalf2(w11.w), d3, s11);

            acc[oc] = (s00 + s10) + (s01 + s11);
        }

        uint4 packed;
        packed.x = uint(pack_clamp_s8(int4(round((float4(acc[0],  acc[1],  acc[2],  acc[3])  + NE_PRE_B[0]) * NE_INV_S_PRE[0]))));
        packed.y = uint(pack_clamp_s8(int4(round((float4(acc[4],  acc[5],  acc[6],  acc[7])  + NE_PRE_B[1]) * NE_INV_S_PRE[1]))));
        packed.z = uint(pack_clamp_s8(int4(round((float4(acc[8],  acc[9],  acc[10], acc[11]) + NE_PRE_B[2]) * NE_INV_S_PRE[2]))));
        packed.w = uint(pack_clamp_s8(int4(round((float4(acc[12], acc[13], acc[14], acc[15]) + NE_PRE_B[3]) * NE_INV_S_PRE[3]))));

        uint outAddr = ((outY >> 1u) + 1u) * STRIDE16 + ((outX >> 1u) << 4u) + 16u;
        ScratchBuffer.Store4(outAddr, packed);)HLSL";
    src.replace(bStart, bEnd - bStart, qtrRepl);
    return writeTextFile(outPath, src);
}

// ============================================================================
// 6. PASS 1, 2, 12 (16->32->16 Wave64 Direct-Load Zero-Alloca Inline-Literal)
// ============================================================================
static inline bool generatePass16HLSL(const QuantBlock& qb, const PassLayout& pl, const std::string& outPath, bool safeBounds = false, uint32_t outBaseOverride = 0xFFFFFFFFu) {
    uint32_t effOutBase = (outBaseOverride != 0xFFFFFFFFu) ? outBaseOverride : pl.outBase0;
    std::ostringstream os;
    os << "// NoExcuse-SR Wave64 FP8-Derived 16ch ResBlock (Direct-Load" << (safeBounds ? ", SafeBounds-Flat" : "") << "): " << pl.entryName << "\n";
    os << "cbuffer CsTensorSizes : register(b0) { uint4 tensorSizes[17]; };\n";
    os << "RWByteAddressBuffer ScratchBuffer : register(u13);\n\n";
    os << R"HLSL(int Dot16(uint4 v, uint4 w, int acc) {
    acc = dot4add_i8packed(v.x, w.x, acc);
    acc = dot4add_i8packed(v.y, w.y, acc);
    acc = dot4add_i8packed(v.z, w.z, acc);
    acc = dot4add_i8packed(v.w, w.w, acc);
    return acc;
}
uint PackF4(int4 a, float4 k, float4 d) {
    return uint(pack_clamp_s8(int4(round(float4(a) * k + d))));
}
uint PackResF4(uint skipPk, int4 a, float4 k, float4 d, float4 ks) {
    int4 s = unpack_s8s32(int8_t4_packed(skipPk));
    return uint(pack_clamp_s8(int4(round(float4(a) * k + float4(s) * ks + d))));
}

[WaveSize(64)]
[numthreads(64, 1, 1)]
void )HLSL" << pl.entryName << "(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {\n";

    os << "    const uint x = gid.x * 64u + gtid, y = gid.y;\n";
    os << "    if (x > " << pl.maxX << "u || y > " << pl.maxY << "u) return;\n";
    if (safeBounds) {
        os << "    const uint2 dim = ScratchBuffer.Load2(0u);\n";
    } else {
        os << "    const uint2 dim = tensorSizes[" << pl.cbIdx << "].xy;\n";
    }
    os << "    if (x >= dim.x || y >= dim.y) return;\n\n";
    os << "    int4 a0 = int4(0,0,0,0), a1 = int4(0,0,0,0), a2 = int4(0,0,0,0), a3 = int4(0,0,0,0);\n";
    os << "    uint4 skip0 = uint4(0,0,0,0);\n";
    os << "    const uint base0 = " << pl.inBase0 << "u + y * " << pl.rowStride << "u + x * 16u;\n";

    const char* comp[4] = {".x",".y",".z",".w"};
    uint32_t pw[4];
    for (int dy = 0; dy < 3; ++dy) {
        for (int dx = 0; dx < 3; ++dx) {
            int t = dy * 3 + dx;
            if (safeBounds && !(dy == 1 && dx == 1)) {
                os << "    {\n        uint4 v = uint4(0u, 0u, 0u, 0u);\n";
                os << "        if (uint(int(x) + " << (dx - 1) << ") < dim.x && uint(int(y) + " << (dy - 1) << ") < dim.y)\n";
                os << "            v = ScratchBuffer.Load4(base0 + " << (dy * pl.rowStride + dx * 16u) << "u);\n";
            } else {
                os << "    {\n        uint4 v = ScratchBuffer.Load4(base0 + " << (dy * pl.rowStride + dx * 16u) << "u);\n";
            }
            if (dy == 1 && dx == 1) os << "        skip0 = v;\n";
            for (int og = 0; og < 4; ++og) {
                const char* an = (og == 0) ? "a0" : (og == 1) ? "a1" : (og == 2) ? "a2" : "a3";
                for (int r = 0; r < 4; ++r) {
                    int oc = og * 4 + r;
                    pack16_s8(&qb.w1.wq[(t * 16 + oc) * 16], pw);
                    os << "        " << an << comp[r] << " = Dot16(v, " << u4Lit(pw) << ", " << an << comp[r] << ");\n";
                }
            }
            os << "    }\n";
        }
    }
    os << "    const uint4 s1 = uint4(\n";
    for (int og = 0; og < 4; ++og) {
        int b = og * 4;
        os << "        PackF4(a" << og << ", " << f4Lit(qb.w1.k[b], qb.w1.k[b+1], qb.w1.k[b+2], qb.w1.k[b+3])
           << ", " << f4Lit(qb.w1.d[b], qb.w1.d[b+1], qb.w1.d[b+2], qb.w1.d[b+3]) << ")" << (og < 3 ? "," : ");\n") << "\n";
    }
    for (int h = 0; h < 2; ++h) {
        os << "    uint4 h" << h << ";\n    {\n        int4 t;\n";
        for (int og = 0; og < 4; ++og) {
            int b = h * 16 + og * 4;
            os << "        t = int4(0,0,0,0);\n";
            for (int r = 0; r < 4; ++r) {
                pack16_s8(&qb.w2.wq[(b + r) * 16], pw);
                os << "        t" << comp[r] << " = Dot16(s1, " << u4Lit(pw) << ", 0);\n";
            }
            os << "        h" << h << comp[og] << " = PackF4(t, "
               << f4Lit(qb.w2.k[b], qb.w2.k[b+1], qb.w2.k[b+2], qb.w2.k[b+3]) << ", "
               << f4Lit(qb.w2.d[b], qb.w2.d[b+1], qb.w2.d[b+2], qb.w2.d[b+3]) << ");\n";
        }
        os << "    }\n";
    }
    os << "    uint4 outV;\n    {\n        int4 t;\n";
    for (int og = 0; og < 4; ++og) {
        int b = og * 4;
        for (int r = 0; r < 4; ++r) {
            uint32_t pw0[4], pw1[4];
            pack16_s8(&qb.w3.wq[(b + r) * 32 + 0],  pw0);
            pack16_s8(&qb.w3.wq[(b + r) * 32 + 16], pw1);
            os << "        t" << comp[r] << " = Dot16(h1, " << u4Lit(pw1) << ", Dot16(h0, " << u4Lit(pw0) << ", 0));\n";
        }
        os << "        outV" << comp[og] << " = PackResF4(skip0" << comp[og] << ", t, "
           << f4Lit(qb.w3.k[b], qb.w3.k[b+1], qb.w3.k[b+2], qb.w3.k[b+3]) << ", "
           << f4Lit(qb.w3.d[b], qb.w3.d[b+1], qb.w3.d[b+2], qb.w3.d[b+3]) << ", "
           << f4Lit(qb.w3.ks[b], qb.w3.ks[b+1], qb.w3.ks[b+2], qb.w3.ks[b+3]) << ");\n";
    }
    os << "    }\n";
    os << "    ScratchBuffer.Store4(" << effOutBase << "u + (y + 1u) * " << pl.rowStride << "u + (x + 1u) * 16u, outV);\n";
    os << "}\n";
    return writeTextFile(outPath, os.str());
}

// ============================================================================
// 7. PASS 3 (2x2 Stride-2 Downsample 16->32, Wave64 Zero-Alloca Inline-Literal)
// ============================================================================
static inline bool generatePass3HLSL(const QuantConv& qc, bool is1080p, const std::string& outPath, bool halfWidth = false) {
    uint32_t maxX = is1080p ? 479u : 959u, maxY = is1080p ? 269u : 539u;
    uint32_t s16 = is1080p ? 15392u : 30752u, s32 = is1080p ? 7712u : 15392u;
    uint32_t bOut0 = is1080p ? 8342464u : 33273664u, bOut1 = is1080p ? 10440128u : 41616128u;

    std::ostringstream os;
    os << "// NoExcuse-SR Wave64 FP8-Derived pass3 (16->32 2x2 downsample, bucket=" << (is1080p ? "A" : "B") << (halfWidth ? ", HW" : "") << ")\n";
    os << "RWByteAddressBuffer ScratchBuffer : register(u13);\n\n";
    os << R"HLSL(int Dot16(uint4 v, uint4 w, int acc) {
    acc = dot4add_i8packed(v.x, w.x, acc);
    acc = dot4add_i8packed(v.y, w.y, acc);
    acc = dot4add_i8packed(v.z, w.z, acc);
    acc = dot4add_i8packed(v.w, w.w, acc);
    return acc;
}
uint PackF4(int4 a, float4 k, float4 d) {
    return uint(pack_clamp_s8(int4(round(float4(a) * k + d))));
}

[WaveSize(64)]
[numthreads(64, 1, 1)]
void fsr4_model_v07_fp8_no_scale_pass3(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {
    const uint x = gid.x * 64u + gtid, y = gid.y;
)HLSL";
    os << "    if (x > " << maxX << "u || y > " << maxY << "u) return;\n";
    os << "    const uint r0 = (y * 2u + 1u) * " << s16 << "u + (x * 2u + 1u) * 16u;\n";
    os << "    const uint r1 = r0 + " << s16 << "u;\n";
    if (halfWidth) {
        os << "    const uint2 inDim = ScratchBuffer.Load2(0u);\n";
        os << "    const uint2 outDim = (inDim + 1u) >> 1u;\n";
        os << "    if (x >= outDim.x || y >= outDim.y) return;\n";
        os << "    const bool okX1 = (x * 2u + 1u) < inDim.x, okY1 = (y * 2u + 1u) < inDim.y;\n";
        os << "    const uint4 t00 = ScratchBuffer.Load4(r0);\n";
        os << "    const uint4 t01 = okX1 ? ScratchBuffer.Load4(r0 + 16u) : uint4(0u,0u,0u,0u);\n";
        os << "    const uint4 t10 = okY1 ? ScratchBuffer.Load4(r1) : uint4(0u,0u,0u,0u);\n";
        os << "    const uint4 t11 = (okX1 && okY1) ? ScratchBuffer.Load4(r1 + 16u) : uint4(0u,0u,0u,0u);\n";
    } else {
        os << "    const uint4 t00 = ScratchBuffer.Load4(r0), t01 = ScratchBuffer.Load4(r0 + 16u);\n";
        os << "    const uint4 t10 = ScratchBuffer.Load4(r1), t11 = ScratchBuffer.Load4(r1 + 16u);\n";
    }

    const char* comp[4] = {".x",".y",".z",".w"};
    for (int pl = 0; pl < 2; ++pl) {
        os << "    uint4 out" << pl << ";\n    {\n        int4 a;\n";
        for (int og = 0; og < 4; ++og) {
            int b = pl * 16 + og * 4;
            for (int r = 0; r < 4; ++r) {
                int oc = b + r;
                uint32_t w0[4], w1[4], w2[4], w3[4];
                pack16_s8(&qc.wq[(0 * 32 + oc) * 16], w0);
                pack16_s8(&qc.wq[(1 * 32 + oc) * 16], w1);
                pack16_s8(&qc.wq[(2 * 32 + oc) * 16], w2);
                pack16_s8(&qc.wq[(3 * 32 + oc) * 16], w3);
                os << "        a" << comp[r] << " = Dot16(t11, " << u4Lit(w3) << ", Dot16(t10, " << u4Lit(w2)
                   << ", Dot16(t01, " << u4Lit(w1) << ", Dot16(t00, " << u4Lit(w0) << ", 0))));\n";
            }
            os << "        out" << pl << comp[og] << " = PackF4(a, "
               << f4Lit(qc.k[b], qc.k[b+1], qc.k[b+2], qc.k[b+3]) << ", "
               << f4Lit(qc.d[b], qc.d[b+1], qc.d[b+2], qc.d[b+3]) << ");\n";
        }
        os << "    }\n";
    }
    os << "    const uint outRel = (y + 1u) * " << s32 << "u + (x + 1u) * 16u;\n";
    os << "    ScratchBuffer.Store4(" << bOut0 << "u + outRel, out0);\n";
    os << "    ScratchBuffer.Store4(" << bOut1 << "u + outRel, out1);\n";
    os << "}\n";
    return writeTextFile(outPath, os.str());
}

// ============================================================================
// 8. PASS 4, 5, 10 (32->64->32 Wave64 Direct-Load Zero-Alloca Inline-Literal)
// ============================================================================
static inline bool generatePass32HLSL(const QuantBlock& qb, const PassLayout& pl, const std::string& outPath, bool halfWidth = false) {
    std::ostringstream os;
    os << "// NoExcuse-SR Wave64 FP8-Derived 32ch Split-Conv ResBlock (Direct-Load" << (halfWidth ? ", HW" : "") << "): " << pl.entryName << "\n";
    os << "cbuffer CsTensorSizes : register(b0) { uint4 tensorSizes[17]; };\n";
    os << "RWByteAddressBuffer ScratchBuffer : register(u13);\n\n";
    os << R"HLSL(int Dot16(uint4 v, uint4 w, int acc) {
    acc = dot4add_i8packed(v.x, w.x, acc);
    acc = dot4add_i8packed(v.y, w.y, acc);
    acc = dot4add_i8packed(v.z, w.z, acc);
    acc = dot4add_i8packed(v.w, w.w, acc);
    return acc;
}
uint PackF4(int4 a, float4 k, float4 d) {
    return uint(pack_clamp_s8(int4(round(float4(a) * k + d))));
}
uint PackResF4(uint skipPk, int4 a, float4 k, float4 d, float4 ks) {
    int4 s = unpack_s8s32(int8_t4_packed(skipPk));
    return uint(pack_clamp_s8(int4(round(float4(a) * k + float4(s) * ks + d))));
}

[WaveSize(64)]
[numthreads(64, 1, 1)]
void )HLSL" << pl.entryName << "(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {\n";

    os << "    const uint x = gid.x * 64u + gtid, y = gid.y;\n";
    os << "    if (x > " << pl.maxX << "u || y > " << pl.maxY << "u) return;\n";
    if (halfWidth) {
        os << "    const uint2 dim = (ScratchBuffer.Load2(0u) + 1u) >> 1u;\n";
    } else {
        os << "    const uint2 dim = tensorSizes[" << pl.cbIdx << "].xy;\n";
    }
    os << "    if (x >= dim.x || y >= dim.y) return;\n\n";
    os << "    int4 a0 = int4(0,0,0,0), a1 = int4(0,0,0,0), a2 = int4(0,0,0,0), a3 = int4(0,0,0,0);\n";
    os << "    uint4 skip0 = uint4(0,0,0,0);\n";
    os << "    const uint base0 = " << pl.inBase0 << "u + y * " << pl.rowStride << "u + x * 16u;\n";

    const char* comp[4] = {".x",".y",".z",".w"};
    uint32_t pw[4];
    for (int dy = 0; dy < 3; ++dy) {
        for (int dx = 0; dx < 3; ++dx) {
            int t = dy * 3 + dx;
            if (halfWidth && !(dy == 1 && dx == 1)) {
                os << "    {\n        uint4 v = uint4(0u, 0u, 0u, 0u);\n";
                os << "        if (uint(int(x) + " << (dx - 1) << ") < dim.x && uint(int(y) + " << (dy - 1) << ") < dim.y)\n";
                os << "            v = ScratchBuffer.Load4(base0 + " << (dy * pl.rowStride + dx * 16u) << "u);\n";
            } else {
                os << "    {\n        uint4 v = ScratchBuffer.Load4(base0 + " << (dy * pl.rowStride + dx * 16u) << "u);\n";
            }
            if (dy == 1 && dx == 1) os << "        skip0 = v;\n";
            for (int og = 0; og < 4; ++og) {
                const char* an = (og == 0) ? "a0" : (og == 1) ? "a1" : (og == 2) ? "a2" : "a3";
                for (int r = 0; r < 4; ++r) {
                    pack16_s8(&qb.w1.wq[(t * 16 + og * 4 + r) * 16], pw);
                    os << "        " << an << comp[r] << " = Dot16(v, " << u4Lit(pw) << ", " << an << comp[r] << ");\n";
                }
            }
            os << "    }\n";
        }
    }
    os << "    const uint4 s1 = uint4(\n";
    for (int og = 0; og < 4; ++og) {
        int b = og * 4;
        os << "        PackF4(a" << og << ", " << f4Lit(qb.w1.k[b], qb.w1.k[b+1], qb.w1.k[b+2], qb.w1.k[b+3])
           << ", " << f4Lit(qb.w1.d[b], qb.w1.d[b+1], qb.w1.d[b+2], qb.w1.d[b+3]) << ")" << (og < 3 ? "," : ");\n") << "\n";
    }
    os << "    const uint cRel = (y + 1u) * " << pl.rowStride << "u + (x + 1u) * 16u;\n";
    os << "    const uint4 in1 = ScratchBuffer.Load4(" << pl.inBase1 << "u + cRel);\n\n";

    for (int q = 0; q < 4; ++q) {
        os << "    uint4 h" << q << ";\n    {\n        int4 t;\n";
        for (int rg = 0; rg < 4; ++rg) {
            int b = q * 16 + rg * 4;
            for (int r = 0; r < 4; ++r) {
                uint32_t w0[4], w1[4];
                pack16_s8(&qb.w2.wq[(b + r) * 32 + 0],  w0);
                pack16_s8(&qb.w2.wq[(b + r) * 32 + 16], w1);
                os << "        t" << comp[r] << " = Dot16(in1, " << u4Lit(w1) << ", Dot16(s1, " << u4Lit(w0) << ", 0));\n";
            }
            os << "        h" << q << comp[rg] << " = PackF4(t, "
               << f4Lit(qb.w2.k[b], qb.w2.k[b+1], qb.w2.k[b+2], qb.w2.k[b+3]) << ", "
               << f4Lit(qb.w2.d[b], qb.w2.d[b+1], qb.w2.d[b+2], qb.w2.d[b+3]) << ");\n";
        }
        os << "    }\n";
    }
    for (int p = 0; p < 2; ++p) {
        os << "    uint4 out" << p << ";\n    {\n        int4 t;\n";
        const char* skName = (p == 0) ? "skip0" : "in1";
        for (int rg = 0; rg < 4; ++rg) {
            int b = p * 16 + rg * 4;
            for (int r = 0; r < 4; ++r) {
                uint32_t w0[4], w1[4], w2[4], w3[4];
                pack16_s8(&qb.w3.wq[(b + r) * 64 + 0],  w0);
                pack16_s8(&qb.w3.wq[(b + r) * 64 + 16], w1);
                pack16_s8(&qb.w3.wq[(b + r) * 64 + 32], w2);
                pack16_s8(&qb.w3.wq[(b + r) * 64 + 48], w3);
                os << "        t" << comp[r] << " = Dot16(h3, " << u4Lit(w3) << ", Dot16(h2, " << u4Lit(w2)
                   << ", Dot16(h1, " << u4Lit(w1) << ", Dot16(h0, " << u4Lit(w0) << ", 0))));\n";
            }
            os << "        out" << p << comp[rg] << " = PackResF4(" << skName << comp[rg] << ", t, "
               << f4Lit(qb.w3.k[b], qb.w3.k[b+1], qb.w3.k[b+2], qb.w3.k[b+3]) << ", "
               << f4Lit(qb.w3.d[b], qb.w3.d[b+1], qb.w3.d[b+2], qb.w3.d[b+3]) << ", "
               << f4Lit(qb.w3.ks[b], qb.w3.ks[b+1], qb.w3.ks[b+2], qb.w3.ks[b+3]) << ");\n";
        }
        os << "    }\n";
    }
    os << "    ScratchBuffer.Store4(" << pl.outBase0 << "u + cRel, out0);\n";
    os << "    ScratchBuffer.Store4(" << pl.outBase1 << "u + cRel, out1);\n";
    os << "}\n";
    return writeTextFile(outPath, os.str());
}

// ============================================================================
// 9. PASS 6 (2x2 Stride-2 Downsample 32->64, Wave32 Hardware INT8 WMMA 0x51000C28)
// ============================================================================
static inline bool generatePass6HLSL(const QuantConv& qc, bool is1080p, const std::string& outPath) {
    uint32_t maxX = is1080p ? 239u : 479u, maxY = is1080p ? 134u : 269u;
    uint32_t s32 = is1080p ? 7712u : 15392u, s64 = is1080p ? 3872u : 7712u;
    uint32_t bIn0 = is1080p ? 8342464u : 33273664u, bIn1 = is1080p ? 10440128u : 41616128u;
    uint32_t bOut = is1080p ? 12537792u : 49958592u, pl64 = is1080p ? 530464u : 2097664u;

    // Pack W_P6[oc * 8 + k] where k = tp * 2 + ip (tp=0..3, ip=0..1) -> 512 uint4s (8 KB)
    std::vector<uint32_t> wFlat(512 * 4);
    for (int oc = 0; oc < 64; ++oc) {
        for (int tp = 0; tp < 4; ++tp) {
            for (int ip = 0; ip < 2; ++ip) {
                pack16_s8(&qc.wq[(tp * 64 + oc) * 32 + ip * 16], &wFlat[(oc * 8 + tp * 2 + ip) * 4]);
            }
        }
    }
    // Even/Odd ordered K and D for WMMA halfWave: [pl][halfWave][0..7] -> 16 float4s
    std::vector<float> kEO(64), dEO(64);
    for (int pl = 0; pl < 4; ++pl) {
        for (int i = 0; i < 8; ++i) {
            kEO[pl * 16 + i]     = qc.k[pl * 16 + i * 2];
            kEO[pl * 16 + 8 + i] = qc.k[pl * 16 + i * 2 + 1];
            dEO[pl * 16 + i]     = qc.d[pl * 16 + i * 2];
            dEO[pl * 16 + 8 + i] = qc.d[pl * 16 + i * 2 + 1];
        }
    }

    std::ostringstream os;
    os << "// NoExcuse-SR Wave32 Hardware INT8 WMMA pass6 (32->64 2x2 downsample, bucket=" << (is1080p ? "A" : "B") << ")\n";
    os << "RWByteAddressBuffer ScratchBuffer                : register(u13);\n";
    os << "RWByteAddressBuffer AmdExtD3DShaderIntrinsicsUAV : register(u0, space2147420894);\n\n";
    emitConstU4Array(os, "W_P6", wFlat);
    emitConstF4Array(os, "K_P6", kEO);
    emitConstF4Array(os, "D_P6", dEO);
    os << R"HLSL(
uint AmdExtOp(uint op, uint a, uint b) {
    uint prev;
    AmdExtD3DShaderIntrinsicsUAV.InterlockedCompareExchange(op, a, b, prev);
    return prev;
}
struct Acc16 { int r0, r1, r2, r3, r4, r5, r6, r7; };
Acc16 ZeroAcc() { Acc16 a = {0,0,0,0,0,0,0,0}; return a; }
Acc16 WmmaI8(uint4 a, uint4 b, Acc16 c) {
    AmdExtOp(0x50010028u, a.x, a.y); AmdExtOp(0x50010128u, a.z, a.w);
    AmdExtOp(0x50020028u, b.x, b.y); AmdExtOp(0x50020128u, b.z, b.w);
    AmdExtOp(0x50030028u, asuint(c.r0), asuint(c.r1)); AmdExtOp(0x50030128u, asuint(c.r2), asuint(c.r3));
    AmdExtOp(0x50031028u, asuint(c.r4), asuint(c.r5)); AmdExtOp(0x50031128u, asuint(c.r6), asuint(c.r7));
    AmdExtOp(0x51000C28u, 0u, 0u);
    Acc16 o;
    o.r0 = asint(AmdExtOp(0x52000028u, 0u, 0u)); o.r1 = asint(AmdExtOp(0x52000128u, 0u, 0u));
    o.r2 = asint(AmdExtOp(0x52000228u, 0u, 0u)); o.r3 = asint(AmdExtOp(0x52000328u, 0u, 0u));
    o.r4 = asint(AmdExtOp(0x52001028u, 0u, 0u)); o.r5 = asint(AmdExtOp(0x52001128u, 0u, 0u));
    o.r6 = asint(AmdExtOp(0x52001228u, 0u, 0u)); o.r7 = asint(AmdExtOp(0x52001328u, 0u, 0u));
    return o;
}
uint2 PackHalfF(Acc16 a, float4 k0, float4 k1, float4 d0, float4 d1) {
    return uint2(
        uint(pack_clamp_s8(int4(round(float4(a.r0,a.r1,a.r2,a.r3) * k0 + d0)))),
        uint(pack_clamp_s8(int4(round(float4(a.r4,a.r5,a.r6,a.r7) * k1 + d1)))));
}
uint4 InterleaveEvenOdd(uint2 e, uint2 o) {
    uint w0 = (e.x & 0xFFu) | ((o.x & 0xFFu) << 8) | ((e.x & 0xFF00u) << 8) | ((o.x & 0xFF00u) << 16);
    uint w1 = ((e.x >> 16) & 0xFFu) | (((o.x >> 16) & 0xFFu) << 8) | ((e.x >> 8) & 0xFF0000u) | (o.x & 0xFF000000u);
    uint w2 = (e.y & 0xFFu) | ((o.y & 0xFFu) << 8) | ((e.y & 0xFF00u) << 8) | ((o.y & 0xFF00u) << 16);
    uint w3 = ((e.y >> 16) & 0xFFu) | (((o.y >> 16) & 0xFFu) << 8) | ((e.y >> 8) & 0xFF0000u) | (o.y & 0xFF000000u);
    return uint4(w0, w1, w2, w3);
}
uint4 FinalizeDualF(Acc16 a0, Acc16 a1, uint peer, uint halfW, uint kb) {
    uint2 p0 = PackHalfF(a0, K_P6[kb], K_P6[kb+1u], D_P6[kb], D_P6[kb+1u]);
    uint2 p1 = PackHalfF(a1, K_P6[kb], K_P6[kb+1u], D_P6[kb], D_P6[kb+1u]);
    uint2 mySend = (halfW == 0u) ? p1 : p0;
    uint2 got = uint2(WaveReadLaneAt(mySend.x, peer), WaveReadLaneAt(mySend.y, peer));
    if (halfW == 0u) return InterleaveEvenOdd(p0, got);
    else             return InterleaveEvenOdd(got, p1);
}

[WaveSize(32)]
[numthreads(64, 1, 1)]
void fsr4_model_v07_fp8_no_scale_pass6(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {
    const uint gx0 = gid.x * 64u, y = gid.y;
)HLSL";
    os << "    if (y > " << maxY << "u || gx0 > " << maxX << "u) return;\n";
    os << "    const uint lane = gtid & 31u, lane16 = lane & 15u, halfWave = lane >> 4, peer = lane ^ 16u, x_my = gx0 + gtid;\n";
    os << "    const uint r0 = (y * 2u + 1u) * " << s32 << "u + (x_my * 2u + 1u) * 16u, r1 = r0 + " << s32 << "u;\n";
    os << "    const bool ok = (x_my <= " << maxX << "u);\n";
    os << "    const uint4 inMy[8] = {\n"
       << "        ok ? ScratchBuffer.Load4(" << bIn0 << "u + r0)       : uint4(0,0,0,0),\n"
       << "        ok ? ScratchBuffer.Load4(" << bIn1 << "u + r0)       : uint4(0,0,0,0),\n"
       << "        ok ? ScratchBuffer.Load4(" << bIn0 << "u + r0 + 16u) : uint4(0,0,0,0),\n"
       << "        ok ? ScratchBuffer.Load4(" << bIn1 << "u + r0 + 16u) : uint4(0,0,0,0),\n"
       << "        ok ? ScratchBuffer.Load4(" << bIn0 << "u + r1)       : uint4(0,0,0,0),\n"
       << "        ok ? ScratchBuffer.Load4(" << bIn1 << "u + r1)       : uint4(0,0,0,0),\n"
       << "        ok ? ScratchBuffer.Load4(" << bIn0 << "u + r1 + 16u) : uint4(0,0,0,0),\n"
       << "        ok ? ScratchBuffer.Load4(" << bIn1 << "u + r1 + 16u) : uint4(0,0,0,0)\n    };\n";
    os << "    const uint outRel = (y + 1u) * " << s64 << "u + (x_my + 1u) * 16u;\n";
    os << "    [unroll] for (uint pair = 0u; pair < 2u; ++pair) {\n";
    os << "        uint pl0 = pair * 2u, pl1 = pl0 + 1u;\n";
    os << "        Acc16 a0_t0 = ZeroAcc(), a0_t1 = ZeroAcc(), a1_t0 = ZeroAcc(), a1_t1 = ZeroAcc();\n";
    os << "        [unroll] for (uint k = 0u; k < 8u; ++k) {\n";
    os << "            uint4 m = inMy[k];\n";
    os << "            uint4 p = uint4(WaveReadLaneAt(m.x, peer), WaveReadLaneAt(m.y, peer), WaveReadLaneAt(m.z, peer), WaveReadLaneAt(m.w, peer));\n";
    os << "            uint4 b0 = (halfWave == 0u) ? m : p, b1 = (halfWave == 0u) ? p : m;\n";
    os << "            uint4 w0 = W_P6[(pl0 * 16u + lane16) * 8u + k];\n";
    os << "            uint4 w1 = W_P6[(pl1 * 16u + lane16) * 8u + k];\n";
    os << "            a0_t0 = WmmaI8(w0, b0, a0_t0); a0_t1 = WmmaI8(w0, b1, a0_t1);\n";
    os << "            a1_t0 = WmmaI8(w1, b0, a1_t0); a1_t1 = WmmaI8(w1, b1, a1_t1);\n";
    os << "        }\n";
    os << "        uint4 out0 = FinalizeDualF(a0_t0, a0_t1, peer, halfWave, pl0 * 4u + halfWave * 2u);\n";
    os << "        uint4 out1 = FinalizeDualF(a1_t0, a1_t1, peer, halfWave, pl1 * 4u + halfWave * 2u);\n";
    os << "        if (ok) {\n";
    os << "            ScratchBuffer.Store4(" << bOut << "u + pl0 * " << pl64 << "u + outRel, out0);\n";
    os << "            ScratchBuffer.Store4(" << bOut << "u + pl1 * " << pl64 << "u + outRel, out1);\n";
    os << "        }\n    }\n}\n";
    return writeTextFile(outPath, os.str());
}

// ============================================================================
// 9B. PASS 6 RDNA 2 (2x2 Stride-2 Downsample 32->64, Wave64 Zero-Alloca DP4A, Zero WMMA)
// ============================================================================
static inline bool generatePass6RDNA2HLSL(const QuantConv& qc, bool is1080p, const std::string& outPath, bool halfWidth = false) {
    uint32_t maxX = is1080p ? 239u : 479u, maxY = is1080p ? 134u : 269u;
    uint32_t s32 = is1080p ? 7712u : 15392u, s64 = is1080p ? 3872u : 7712u;
    uint32_t bIn0 = is1080p ? 8342464u : 33273664u, bIn1 = is1080p ? 10440128u : 41616128u;
    uint32_t bOut = is1080p ? 12537792u : 49958592u, pl64 = is1080p ? 530464u : 2097664u;

    std::vector<uint32_t> wFlat(512 * 4);
    for (int oc = 0; oc < 64; ++oc)
        for (int tp = 0; tp < 4; ++tp)
            for (int ip = 0; ip < 2; ++ip)
                pack16_s8(&qc.wq[(tp * 64 + oc) * 32 + ip * 16], &wFlat[(oc * 8 + tp * 2 + ip) * 4]);

    std::ostringstream os;
    os << "// NoExcuse-SR RDNA 2 Wave64 Zero-Alloca DP4A pass6 (32->64 2x2 downsample, bucket=" << (is1080p ? "A" : "B") << ")\n";
    os << "RWByteAddressBuffer ScratchBuffer : register(u13);\n\n";
    emitConstU4Array(os, "W_P6", wFlat);
    emitConstF4Array(os, "K_P6", qc.k);
    emitConstF4Array(os, "D_P6", qc.d);
    os << R"HLSL(
int Dot16(uint4 v, uint4 w, int acc) {
    acc = dot4add_i8packed(v.x, w.x, acc);
    acc = dot4add_i8packed(v.y, w.y, acc);
    acc = dot4add_i8packed(v.z, w.z, acc);
    acc = dot4add_i8packed(v.w, w.w, acc);
    return acc;
}
uint PackF4(int4 a, float4 k, float4 d) {
    return uint(pack_clamp_s8(int4(round(float4(a) * k + d))));
}
uint Conv128to4P6(uint4 t0, uint4 t1, uint4 t2, uint4 t3, uint4 t4, uint4 t5, uint4 t6, uint4 t7, uint wb, uint kb) {
    int4 a;
    a.x = Dot16(t7, W_P6[wb+7u],  Dot16(t6, W_P6[wb+6u],  Dot16(t5, W_P6[wb+5u],  Dot16(t4, W_P6[wb+4u],
          Dot16(t3, W_P6[wb+3u],  Dot16(t2, W_P6[wb+2u],  Dot16(t1, W_P6[wb+1u],  Dot16(t0, W_P6[wb+0u],  0))))))));
    a.y = Dot16(t7, W_P6[wb+15u], Dot16(t6, W_P6[wb+14u], Dot16(t5, W_P6[wb+13u], Dot16(t4, W_P6[wb+12u],
          Dot16(t3, W_P6[wb+11u], Dot16(t2, W_P6[wb+10u], Dot16(t1, W_P6[wb+9u],  Dot16(t0, W_P6[wb+8u],  0))))))));
    a.z = Dot16(t7, W_P6[wb+23u], Dot16(t6, W_P6[wb+22u], Dot16(t5, W_P6[wb+21u], Dot16(t4, W_P6[wb+20u],
          Dot16(t3, W_P6[wb+19u], Dot16(t2, W_P6[wb+18u], Dot16(t1, W_P6[wb+17u], Dot16(t0, W_P6[wb+16u], 0))))))));
    a.w = Dot16(t7, W_P6[wb+31u], Dot16(t6, W_P6[wb+30u], Dot16(t5, W_P6[wb+29u], Dot16(t4, W_P6[wb+28u],
          Dot16(t3, W_P6[wb+27u], Dot16(t2, W_P6[wb+26u], Dot16(t1, W_P6[wb+25u], Dot16(t0, W_P6[wb+24u], 0))))))));
    return PackF4(a, K_P6[kb], D_P6[kb]);
}
uint4 Conv128to16P6(uint4 t0, uint4 t1, uint4 t2, uint4 t3, uint4 t4, uint4 t5, uint4 t6, uint4 t7, uint wb, uint kb) {
    return uint4(
        Conv128to4P6(t0, t1, t2, t3, t4, t5, t6, t7, wb + 0u,  kb + 0u),
        Conv128to4P6(t0, t1, t2, t3, t4, t5, t6, t7, wb + 32u, kb + 1u),
        Conv128to4P6(t0, t1, t2, t3, t4, t5, t6, t7, wb + 64u, kb + 2u),
        Conv128to4P6(t0, t1, t2, t3, t4, t5, t6, t7, wb + 96u, kb + 3u));
}

[WaveSize(64)]
[numthreads(64, 1, 1)]
void fsr4_model_v07_fp8_no_scale_pass6(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {
    const uint x = gid.x * 64u + gtid, y = gid.y;
)HLSL";
    os << "    if (x > " << maxX << "u || y > " << maxY << "u) return;\n";
    os << "    const uint r0 = (y * 2u + 1u) * " << s32 << "u + (x * 2u + 1u) * 16u, r1 = r0 + " << s32 << "u;\n";
    if (halfWidth) {
        os << "    const uint2 inDim = (ScratchBuffer.Load2(0u) + 1u) >> 1u;\n";
        os << "    const uint2 outDim = (inDim + 1u) >> 1u;\n";
        os << "    if (x >= outDim.x || y >= outDim.y) return;\n";
        os << "    const bool okX1 = (x * 2u + 1u) < inDim.x, okY1 = (y * 2u + 1u) < inDim.y;\n";
        os << "    const uint4 t0 = ScratchBuffer.Load4(" << bIn0 << "u + r0);\n";
        os << "    const uint4 t1 = ScratchBuffer.Load4(" << bIn1 << "u + r0);\n";
        os << "    const uint4 t2 = okX1 ? ScratchBuffer.Load4(" << bIn0 << "u + r0 + 16u) : uint4(0u,0u,0u,0u);\n";
        os << "    const uint4 t3 = okX1 ? ScratchBuffer.Load4(" << bIn1 << "u + r0 + 16u) : uint4(0u,0u,0u,0u);\n";
        os << "    const uint4 t4 = okY1 ? ScratchBuffer.Load4(" << bIn0 << "u + r1) : uint4(0u,0u,0u,0u);\n";
        os << "    const uint4 t5 = okY1 ? ScratchBuffer.Load4(" << bIn1 << "u + r1) : uint4(0u,0u,0u,0u);\n";
        os << "    const uint4 t6 = (okX1 && okY1) ? ScratchBuffer.Load4(" << bIn0 << "u + r1 + 16u) : uint4(0u,0u,0u,0u);\n";
        os << "    const uint4 t7 = (okX1 && okY1) ? ScratchBuffer.Load4(" << bIn1 << "u + r1 + 16u) : uint4(0u,0u,0u,0u);\n";
    } else {
        os << "    const uint4 t0 = ScratchBuffer.Load4(" << bIn0 << "u + r0);\n";
        os << "    const uint4 t1 = ScratchBuffer.Load4(" << bIn1 << "u + r0);\n";
        os << "    const uint4 t2 = ScratchBuffer.Load4(" << bIn0 << "u + r0 + 16u);\n";
        os << "    const uint4 t3 = ScratchBuffer.Load4(" << bIn1 << "u + r0 + 16u);\n";
        os << "    const uint4 t4 = ScratchBuffer.Load4(" << bIn0 << "u + r1);\n";
        os << "    const uint4 t5 = ScratchBuffer.Load4(" << bIn1 << "u + r1);\n";
        os << "    const uint4 t6 = ScratchBuffer.Load4(" << bIn0 << "u + r1 + 16u);\n";
        os << "    const uint4 t7 = ScratchBuffer.Load4(" << bIn1 << "u + r1 + 16u);\n";
    }
    os << "    const uint outRel = (y + 1u) * " << s64 << "u + (x + 1u) * 16u;\n";
    os << "    ScratchBuffer.Store4(" << (bOut + 0u * pl64) << "u + outRel, Conv128to16P6(t0,t1,t2,t3,t4,t5,t6,t7, 0u,   0u));\n";
    os << "    ScratchBuffer.Store4(" << (bOut + 1u * pl64) << "u + outRel, Conv128to16P6(t0,t1,t2,t3,t4,t5,t6,t7, 128u, 4u));\n";
    os << "    ScratchBuffer.Store4(" << (bOut + 2u * pl64) << "u + outRel, Conv128to16P6(t0,t1,t2,t3,t4,t5,t6,t7, 256u, 8u));\n";
    os << "    ScratchBuffer.Store4(" << (bOut + 3u * pl64) << "u + outRel, Conv128to16P6(t0,t1,t2,t3,t4,t5,t6,t7, 384u, 12u));\n";
    os << "}\n";
    return writeTextFile(outPath, os.str());
}

// ============================================================================
// 10. PASS 7 & PASS 8 (64->128->64 Wave64 Direct-Load Zero-Alloca dot4)
// ============================================================================
static inline bool generatePass64HLSL(const QuantBlock& qb, const char* entryName, bool isPass8, bool is1080p, const std::string& outPath, bool halfWidth = false) {
    uint32_t maxX = is1080p ? 239u : 479u, maxY = is1080p ? 134u : 269u;
    uint32_t s64 = is1080p ? 3872u : 7712u, pl64 = is1080p ? 530464u : 2097664u;
    uint32_t baseA = is1080p ? 12537792u : 49958592u;
    uint32_t baseB = is1080p ? 14659648u : 58349248u;
    uint32_t inBase = isPass8 ? baseB : baseA;
    uint32_t outBase = isPass8 ? baseA : baseB;

    std::vector<uint32_t> w1Flat(288 * 4), w2Flat(512 * 4), w3Flat(512 * 4);
    for (int g = 0; g < 2; ++g)
        for (int t = 0; t < 9; ++t)
            for (int oc = 0; oc < 16; ++oc)
                pack16_s8(&qb.w1.wq[((g * 9 + t) * 16 + oc) * 16], &w1Flat[((g * 9 + t) * 16 + oc) * 4]);
    for (int oc = 0; oc < 128; ++oc)
        for (int ip = 0; ip < 4; ++ip)
            pack16_s8(&qb.w2.wq[oc * 64 + ip * 16], &w2Flat[(oc * 4 + ip) * 4]);
    for (int oc = 0; oc < 64; ++oc)
        for (int ip = 0; ip < 8; ++ip)
            pack16_s8(&qb.w3.wq[oc * 128 + ip * 16], &w3Flat[(oc * 8 + ip) * 4]);

    std::ostringstream os;
    os << "// NoExcuse-SR Wave64 Direct-Load Zero-Alloca 64ch ResBlock: " << entryName << " (bucket=" << (is1080p ? "A" : "B") << ")\n";
    os << "RWByteAddressBuffer ScratchBuffer : register(u13);\n\n";
    emitConstU4Array(os, "W1", w1Flat);
    emitConstU4Array(os, "W2", w2Flat);
    emitConstU4Array(os, "W3", w3Flat);
    emitConstF4Array(os, "K1", qb.w1.k); emitConstF4Array(os, "D1", qb.w1.d);
    emitConstF4Array(os, "K2", qb.w2.k); emitConstF4Array(os, "D2", qb.w2.d);
    emitConstF4Array(os, "K3", qb.w3.k); emitConstF4Array(os, "D3", qb.w3.d); emitConstF4Array(os, "KS", qb.w3.ks);

    os << R"HLSL(
int4 Dot16x4(uint4 v, uint4 w0, uint4 w1, uint4 w2, uint4 w3, int4 a) {
    a.x = dot4add_i8packed(v.x, w0.x, a.x); a.y = dot4add_i8packed(v.x, w1.x, a.y); a.z = dot4add_i8packed(v.x, w2.x, a.z); a.w = dot4add_i8packed(v.x, w3.x, a.w);
    a.x = dot4add_i8packed(v.y, w0.y, a.x); a.y = dot4add_i8packed(v.y, w1.y, a.y); a.z = dot4add_i8packed(v.y, w2.y, a.z); a.w = dot4add_i8packed(v.y, w3.y, a.w);
    a.x = dot4add_i8packed(v.z, w0.z, a.x); a.y = dot4add_i8packed(v.z, w1.z, a.y); a.z = dot4add_i8packed(v.z, w2.z, a.z); a.w = dot4add_i8packed(v.z, w3.z, a.w);
    a.x = dot4add_i8packed(v.w, w0.w, a.x); a.y = dot4add_i8packed(v.w, w1.w, a.y); a.z = dot4add_i8packed(v.w, w2.w, a.z); a.w = dot4add_i8packed(v.w, w3.w, a.w);
    return a;
}
uint PackF4(int4 a, float4 k, float4 d) {
    return uint(pack_clamp_s8(int4(round(float4(a) * k + d))));
}
uint PackResF4(uint skipPk, int4 a, float4 k, float4 d, float4 ks) {
    int4 s = unpack_s8s32(int8_t4_packed(skipPk));
    return uint(pack_clamp_s8(int4(round(float4(a) * k + float4(s) * ks + d))));
}
void AccTap16(uint4 v, uint wb, inout int4 a0, inout int4 a1, inout int4 a2, inout int4 a3) {
    a0 = Dot16x4(v, W1[wb+0u],  W1[wb+1u],  W1[wb+2u],  W1[wb+3u],  a0);
    a1 = Dot16x4(v, W1[wb+4u],  W1[wb+5u],  W1[wb+6u],  W1[wb+7u],  a1);
    a2 = Dot16x4(v, W1[wb+8u],  W1[wb+9u],  W1[wb+10u], W1[wb+11u], a2);
    a3 = Dot16x4(v, W1[wb+12u], W1[wb+13u], W1[wb+14u], W1[wb+15u], a3);
}
uint Conv64to4W2(uint4 v0, uint4 v1, uint4 v2, uint4 v3, uint wb, uint kb) {
    int4 a = Dot16x4(v0, W2[wb+0u], W2[wb+4u], W2[wb+8u],  W2[wb+12u], int4(0,0,0,0));
    a = Dot16x4(v1, W2[wb+1u], W2[wb+5u], W2[wb+9u],  W2[wb+13u], a);
    a = Dot16x4(v2, W2[wb+2u], W2[wb+6u], W2[wb+10u], W2[wb+14u], a);
    a = Dot16x4(v3, W2[wb+3u], W2[wb+7u], W2[wb+11u], W2[wb+15u], a);
    return PackF4(a, K2[kb], D2[kb]);
}
uint4 Conv64to16W2(uint4 v0, uint4 v1, uint4 v2, uint4 v3, uint wb, uint kb) {
    return uint4(
        Conv64to4W2(v0, v1, v2, v3, wb + 0u,  kb + 0u),
        Conv64to4W2(v0, v1, v2, v3, wb + 16u, kb + 1u),
        Conv64to4W2(v0, v1, v2, v3, wb + 32u, kb + 2u),
        Conv64to4W2(v0, v1, v2, v3, wb + 48u, kb + 3u));
}
uint Conv128to4W3(uint4 h0, uint4 h1, uint4 h2, uint4 h3, uint4 h4, uint4 h5, uint4 h6, uint4 h7, uint wb, uint kb, uint sk) {
    int4 a = Dot16x4(h0, W3[wb+0u], W3[wb+8u],  W3[wb+16u], W3[wb+24u], int4(0,0,0,0));
    a = Dot16x4(h1, W3[wb+1u], W3[wb+9u],  W3[wb+17u], W3[wb+25u], a);
    a = Dot16x4(h2, W3[wb+2u], W3[wb+10u], W3[wb+18u], W3[wb+26u], a);
    a = Dot16x4(h3, W3[wb+3u], W3[wb+11u], W3[wb+19u], W3[wb+27u], a);
    a = Dot16x4(h4, W3[wb+4u], W3[wb+12u], W3[wb+20u], W3[wb+28u], a);
    a = Dot16x4(h5, W3[wb+5u], W3[wb+13u], W3[wb+21u], W3[wb+29u], a);
    a = Dot16x4(h6, W3[wb+6u], W3[wb+14u], W3[wb+22u], W3[wb+30u], a);
    a = Dot16x4(h7, W3[wb+7u], W3[wb+15u], W3[wb+23u], W3[wb+31u], a);
    return PackResF4(sk, a, K3[kb], D3[kb], KS[kb]);
}
uint4 Conv128to16W3(uint4 h0, uint4 h1, uint4 h2, uint4 h3, uint4 h4, uint4 h5, uint4 h6, uint4 h7, uint wb, uint kb, uint4 sk) {
    return uint4(
        Conv128to4W3(h0, h1, h2, h3, h4, h5, h6, h7, wb + 0u,  kb + 0u, sk.x),
        Conv128to4W3(h0, h1, h2, h3, h4, h5, h6, h7, wb + 32u, kb + 1u, sk.y),
        Conv128to4W3(h0, h1, h2, h3, h4, h5, h6, h7, wb + 64u, kb + 2u, sk.z),
        Conv128to4W3(h0, h1, h2, h3, h4, h5, h6, h7, wb + 96u, kb + 3u, sk.w));
}

[WaveSize(64)]
[numthreads(64, 1, 1)]
void )HLSL" << entryName << "(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {\n";
    os << "    const uint x = gid.x * 64u + gtid, y = gid.y;\n";
    os << "    if (x > " << maxX << "u || y > " << maxY << "u) return;\n";
    if (halfWidth) {
        os << "    const uint2 dim = (((ScratchBuffer.Load2(0u) + 1u) >> 1u) + 1u) >> 1u;\n";
        os << "    if (x >= dim.x || y >= dim.y) return;\n";
    }
    os << "    const uint base0 = " << inBase << "u + y * " << s64 << "u + x * 16u;\n";
    os << "    const uint base1 = " << (inBase + pl64) << "u + y * " << s64 << "u + x * 16u;\n";
    os << "    int4 a0 = int4(0,0,0,0), a1 = int4(0,0,0,0), a2 = int4(0,0,0,0), a3 = int4(0,0,0,0);\n";
    os << "    int4 b0 = int4(0,0,0,0), b1 = int4(0,0,0,0), b2 = int4(0,0,0,0), b3 = int4(0,0,0,0);\n";
    os << "    uint4 skip0 = uint4(0,0,0,0), skip1 = uint4(0,0,0,0);\n";
    for (int dy = 0; dy < 3; ++dy) {
        for (int dx = 0; dx < 3; ++dx) {
            uint32_t off = dy * s64 + dx * 16u;
            uint32_t t = dy * 3 + dx;
            os << "    {\n";
            if (halfWidth && !(dy == 1 && dx == 1)) {
                os << "        uint4 v0 = uint4(0u,0u,0u,0u), v1 = uint4(0u,0u,0u,0u);\n";
                os << "        if (uint(int(x) + " << (dx - 1) << ") < dim.x && uint(int(y) + " << (dy - 1) << ") < dim.y) {\n";
                os << "            v0 = ScratchBuffer.Load4(base0 + " << off << "u);\n";
                os << "            v1 = ScratchBuffer.Load4(base1 + " << off << "u);\n";
                os << "        }\n";
            } else {
                os << "        uint4 v0 = ScratchBuffer.Load4(base0 + " << off << "u);\n";
                os << "        uint4 v1 = ScratchBuffer.Load4(base1 + " << off << "u);\n";
            }
            if (dy == 1 && dx == 1) os << "        skip0 = v0; skip1 = v1;\n";
            os << "        AccTap16(v0, " << (t * 16u) << "u, a0, a1, a2, a3);\n";
            os << "        AccTap16(v1, " << ((9u + t) * 16u) << "u, b0, b1, b2, b3);\n";
            os << "    }\n";
        }
    }
    os << "    const uint4 s1_0 = uint4(PackF4(a0,K1[0],D1[0]), PackF4(a1,K1[1],D1[1]), PackF4(a2,K1[2],D1[2]), PackF4(a3,K1[3],D1[3]));\n";
    os << "    const uint4 s1_1 = uint4(PackF4(b0,K1[4],D1[4]), PackF4(b1,K1[5],D1[5]), PackF4(b2,K1[6],D1[6]), PackF4(b3,K1[7],D1[7]));\n";
    os << "    const uint cRel = (y + 1u) * " << s64 << "u + (x + 1u) * 16u;\n";
    os << "    const uint4 in2 = ScratchBuffer.Load4(" << (inBase + 2u * pl64) << "u + cRel);\n";
    os << "    const uint4 in3 = ScratchBuffer.Load4(" << (inBase + 3u * pl64) << "u + cRel);\n";
    os << "    const uint4 h0 = Conv64to16W2(s1_0, s1_1, in2, in3, 0u,   0u);\n";
    os << "    const uint4 h1 = Conv64to16W2(s1_0, s1_1, in2, in3, 64u,  4u);\n";
    os << "    const uint4 h2 = Conv64to16W2(s1_0, s1_1, in2, in3, 128u, 8u);\n";
    os << "    const uint4 h3 = Conv64to16W2(s1_0, s1_1, in2, in3, 192u, 12u);\n";
    os << "    const uint4 h4 = Conv64to16W2(s1_0, s1_1, in2, in3, 256u, 16u);\n";
    os << "    const uint4 h5 = Conv64to16W2(s1_0, s1_1, in2, in3, 320u, 20u);\n";
    os << "    const uint4 h6 = Conv64to16W2(s1_0, s1_1, in2, in3, 384u, 24u);\n";
    os << "    const uint4 h7 = Conv64to16W2(s1_0, s1_1, in2, in3, 448u, 28u);\n";
    os << "    ScratchBuffer.Store4(" << (outBase + 0u * pl64) << "u + cRel, Conv128to16W3(h0,h1,h2,h3,h4,h5,h6,h7, 0u,   0u,  skip0));\n";
    os << "    ScratchBuffer.Store4(" << (outBase + 1u * pl64) << "u + cRel, Conv128to16W3(h0,h1,h2,h3,h4,h5,h6,h7, 128u, 4u,  skip1));\n";
    os << "    ScratchBuffer.Store4(" << (outBase + 2u * pl64) << "u + cRel, Conv128to16W3(h0,h1,h2,h3,h4,h5,h6,h7, 256u, 8u,  in2));\n";
    os << "    ScratchBuffer.Store4(" << (outBase + 3u * pl64) << "u + cRel, Conv128to16W3(h0,h1,h2,h3,h4,h5,h6,h7, 384u, 12u, in3));\n";
    os << "}\n";
    return writeTextFile(outPath, os.str());
}

// ============================================================================
// 11. PASS 9 (64->128->64 ResBlock + Fused 2x2 Up, Wave64 Direct-Load Zero-Alloca dot4)
// ============================================================================
static inline bool generatePass9HLSL(const QuantBlock& qb, const QuantConv& qup, bool is1080p, const std::string& outPath, bool halfWidth = false) {
    uint32_t maxX = is1080p ? 239u : 479u, maxY = is1080p ? 134u : 269u;
    uint32_t w32 = is1080p ? 480u : 960u, h32 = is1080p ? 270u : 540u;
    uint32_t s64 = is1080p ? 3872u : 7712u, pl64 = is1080p ? 530464u : 2097664u;
    uint32_t s32 = is1080p ? 7712u : 15392u, pl32 = is1080p ? 2097664u : 8342464u;
    uint32_t bIn64 = is1080p ? 12537792u : 49958592u;
    uint32_t bEnc32 = is1080p ? 8342464u : 33273664u;
    uint32_t bOut32 = is1080p ? 14659648u : 58349248u;

    std::vector<uint32_t> w1Flat(288 * 4), w2Flat(512 * 4), w3Flat(512 * 4), wUpFlat(512 * 4);
    for (int g = 0; g < 2; ++g)
        for (int t = 0; t < 9; ++t)
            for (int oc = 0; oc < 16; ++oc)
                pack16_s8(&qb.w1.wq[((g * 9 + t) * 16 + oc) * 16], &w1Flat[((g * 9 + t) * 16 + oc) * 4]);
    for (int oc = 0; oc < 128; ++oc)
        for (int ip = 0; ip < 4; ++ip)
            pack16_s8(&qb.w2.wq[oc * 64 + ip * 16], &w2Flat[(oc * 4 + ip) * 4]);
    for (int oc = 0; oc < 64; ++oc)
        for (int ip = 0; ip < 8; ++ip)
            pack16_s8(&qb.w3.wq[oc * 128 + ip * 16], &w3Flat[(oc * 8 + ip) * 4]);
    for (int sp = 0; sp < 4; ++sp)
        for (int oc = 0; oc < 32; ++oc)
            for (int ip = 0; ip < 4; ++ip)
                pack16_s8(&qup.wq[(sp * 32 + oc) * 64 + ip * 16], &wUpFlat[((sp * 32 + oc) * 4 + ip) * 4]);

    std::ostringstream os;
    os << "// NoExcuse-SR Wave64 Direct-Load Zero-Alloca pass9 (64ch + 2x2 Up + pass5 Skip, bucket=" << (is1080p ? "A" : "B") << ")\n";
    os << "cbuffer CsTensorSizes : register(b0) { uint4 tensorSizes[17]; };\n";
    os << "RWByteAddressBuffer ScratchBuffer : register(u13);\n\n";
    emitConstU4Array(os, "W1", w1Flat);
    emitConstU4Array(os, "W2", w2Flat);
    emitConstU4Array(os, "W3", w3Flat);
    emitConstU4Array(os, "WUP", wUpFlat);
    emitConstF4Array(os, "K1", qb.w1.k); emitConstF4Array(os, "D1", qb.w1.d);
    emitConstF4Array(os, "K2", qb.w2.k); emitConstF4Array(os, "D2", qb.w2.d);
    emitConstF4Array(os, "K3", qb.w3.k); emitConstF4Array(os, "D3", qb.w3.d); emitConstF4Array(os, "KS", qb.w3.ks);
    emitConstF4Array(os, "KU", qup.k);   emitConstF4Array(os, "DU", qup.d);   emitConstF4Array(os, "KSU", qup.ks);

    os << R"HLSL(
int4 Dot16x4(uint4 v, uint4 w0, uint4 w1, uint4 w2, uint4 w3, int4 a) {
    a.x = dot4add_i8packed(v.x, w0.x, a.x); a.y = dot4add_i8packed(v.x, w1.x, a.y); a.z = dot4add_i8packed(v.x, w2.x, a.z); a.w = dot4add_i8packed(v.x, w3.x, a.w);
    a.x = dot4add_i8packed(v.y, w0.y, a.x); a.y = dot4add_i8packed(v.y, w1.y, a.y); a.z = dot4add_i8packed(v.y, w2.y, a.z); a.w = dot4add_i8packed(v.y, w3.y, a.w);
    a.x = dot4add_i8packed(v.z, w0.z, a.x); a.y = dot4add_i8packed(v.z, w1.z, a.y); a.z = dot4add_i8packed(v.z, w2.z, a.z); a.w = dot4add_i8packed(v.z, w3.z, a.w);
    a.x = dot4add_i8packed(v.w, w0.w, a.x); a.y = dot4add_i8packed(v.w, w1.w, a.y); a.z = dot4add_i8packed(v.w, w2.w, a.z); a.w = dot4add_i8packed(v.w, w3.w, a.w);
    return a;
}
uint PackF4(int4 a, float4 k, float4 d) {
    return uint(pack_clamp_s8(int4(round(float4(a) * k + d))));
}
uint PackResF4(uint skipPk, int4 a, float4 k, float4 d, float4 ks) {
    int4 s = unpack_s8s32(int8_t4_packed(skipPk));
    return uint(pack_clamp_s8(int4(round(float4(a) * k + float4(s) * ks + d))));
}
void AccTap16(uint4 v, uint wb, inout int4 a0, inout int4 a1, inout int4 a2, inout int4 a3) {
    a0 = Dot16x4(v, W1[wb+0u],  W1[wb+1u],  W1[wb+2u],  W1[wb+3u],  a0);
    a1 = Dot16x4(v, W1[wb+4u],  W1[wb+5u],  W1[wb+6u],  W1[wb+7u],  a1);
    a2 = Dot16x4(v, W1[wb+8u],  W1[wb+9u],  W1[wb+10u], W1[wb+11u], a2);
    a3 = Dot16x4(v, W1[wb+12u], W1[wb+13u], W1[wb+14u], W1[wb+15u], a3);
}
uint Conv64to4W2(uint4 v0, uint4 v1, uint4 v2, uint4 v3, uint wb, uint kb) {
    int4 a = Dot16x4(v0, W2[wb+0u], W2[wb+4u], W2[wb+8u],  W2[wb+12u], int4(0,0,0,0));
    a = Dot16x4(v1, W2[wb+1u], W2[wb+5u], W2[wb+9u],  W2[wb+13u], a);
    a = Dot16x4(v2, W2[wb+2u], W2[wb+6u], W2[wb+10u], W2[wb+14u], a);
    a = Dot16x4(v3, W2[wb+3u], W2[wb+7u], W2[wb+11u], W2[wb+15u], a);
    return PackF4(a, K2[kb], D2[kb]);
}
uint4 Conv64to16W2(uint4 v0, uint4 v1, uint4 v2, uint4 v3, uint wb, uint kb) {
    return uint4(
        Conv64to4W2(v0, v1, v2, v3, wb + 0u,  kb + 0u),
        Conv64to4W2(v0, v1, v2, v3, wb + 16u, kb + 1u),
        Conv64to4W2(v0, v1, v2, v3, wb + 32u, kb + 2u),
        Conv64to4W2(v0, v1, v2, v3, wb + 48u, kb + 3u));
}
uint Conv128to4W3(uint4 h0, uint4 h1, uint4 h2, uint4 h3, uint4 h4, uint4 h5, uint4 h6, uint4 h7, uint wb, uint kb, uint sk) {
    int4 a = Dot16x4(h0, W3[wb+0u], W3[wb+8u],  W3[wb+16u], W3[wb+24u], int4(0,0,0,0));
    a = Dot16x4(h1, W3[wb+1u], W3[wb+9u],  W3[wb+17u], W3[wb+25u], a);
    a = Dot16x4(h2, W3[wb+2u], W3[wb+10u], W3[wb+18u], W3[wb+26u], a);
    a = Dot16x4(h3, W3[wb+3u], W3[wb+11u], W3[wb+19u], W3[wb+27u], a);
    a = Dot16x4(h4, W3[wb+4u], W3[wb+12u], W3[wb+20u], W3[wb+28u], a);
    a = Dot16x4(h5, W3[wb+5u], W3[wb+13u], W3[wb+21u], W3[wb+29u], a);
    a = Dot16x4(h6, W3[wb+6u], W3[wb+14u], W3[wb+22u], W3[wb+30u], a);
    a = Dot16x4(h7, W3[wb+7u], W3[wb+15u], W3[wb+23u], W3[wb+31u], a);
    return PackResF4(sk, a, K3[kb], D3[kb], KS[kb]);
}
uint4 Conv128to16W3(uint4 h0, uint4 h1, uint4 h2, uint4 h3, uint4 h4, uint4 h5, uint4 h6, uint4 h7, uint wb, uint kb, uint4 sk) {
    return uint4(
        Conv128to4W3(h0, h1, h2, h3, h4, h5, h6, h7, wb + 0u,  kb + 0u, sk.x),
        Conv128to4W3(h0, h1, h2, h3, h4, h5, h6, h7, wb + 32u, kb + 1u, sk.y),
        Conv128to4W3(h0, h1, h2, h3, h4, h5, h6, h7, wb + 64u, kb + 2u, sk.z),
        Conv128to4W3(h0, h1, h2, h3, h4, h5, h6, h7, wb + 96u, kb + 3u, sk.w));
}
uint Conv64to4Up(uint4 r0, uint4 r1, uint4 r2, uint4 r3, uint wb, uint kb, uint sk) {
    int4 a = Dot16x4(r0, WUP[wb+0u], WUP[wb+4u], WUP[wb+8u],  WUP[wb+12u], int4(0,0,0,0));
    a = Dot16x4(r1, WUP[wb+1u], WUP[wb+5u], WUP[wb+9u],  WUP[wb+13u], a);
    a = Dot16x4(r2, WUP[wb+2u], WUP[wb+6u], WUP[wb+10u], WUP[wb+14u], a);
    a = Dot16x4(r3, WUP[wb+3u], WUP[wb+7u], WUP[wb+11u], WUP[wb+15u], a);
    return PackResF4(sk, a, KU[kb], DU[kb], KSU[kb]);
}
uint4 Conv64to16Up(uint4 r0, uint4 r1, uint4 r2, uint4 r3, uint wb, uint kb, uint4 sk) {
    return uint4(
        Conv64to4Up(r0, r1, r2, r3, wb + 0u,  kb + 0u, sk.x),
        Conv64to4Up(r0, r1, r2, r3, wb + 16u, kb + 1u, sk.y),
        Conv64to4Up(r0, r1, r2, r3, wb + 32u, kb + 2u, sk.z),
        Conv64to4Up(r0, r1, r2, r3, wb + 48u, kb + 3u, sk.w));
}

[WaveSize(64)]
[numthreads(64, 1, 1)]
void fsr4_model_v07_fp8_no_scale_pass9(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {
    const uint x = gid.x * 64u + gtid, y = gid.y;
)HLSL";
    os << "    if (x > " << maxX << "u || y > " << maxY << "u) return;\n";
    if (halfWidth) {
        os << "    const uint2 outDim = (ScratchBuffer.Load2(0u) + 1u) >> 1u;\n";
        os << "    const uint2 dim = (outDim + 1u) >> 1u;\n";
    } else {
        os << "    const uint2 dim = tensorSizes[9].xy;\n";
    }
    os << "    if (x >= dim.x || y >= dim.y) return;\n";
    os << "    const uint base0 = " << bIn64 << "u + y * " << s64 << "u + x * 16u;\n";
    os << "    const uint base1 = " << (bIn64 + pl64) << "u + y * " << s64 << "u + x * 16u;\n";
    os << "    int4 a0 = int4(0,0,0,0), a1 = int4(0,0,0,0), a2 = int4(0,0,0,0), a3 = int4(0,0,0,0);\n";
    os << "    int4 b0 = int4(0,0,0,0), b1 = int4(0,0,0,0), b2 = int4(0,0,0,0), b3 = int4(0,0,0,0);\n";
    os << "    uint4 skip0 = uint4(0,0,0,0), skip1 = uint4(0,0,0,0);\n";
    for (int dy = 0; dy < 3; ++dy) {
        for (int dx = 0; dx < 3; ++dx) {
            uint32_t off = dy * s64 + dx * 16u;
            uint32_t t = dy * 3 + dx;
            os << "    {\n";
            if (halfWidth && !(dy == 1 && dx == 1)) {
                os << "        uint4 v0 = uint4(0u,0u,0u,0u), v1 = uint4(0u,0u,0u,0u);\n";
                os << "        if (uint(int(x) + " << (dx - 1) << ") < dim.x && uint(int(y) + " << (dy - 1) << ") < dim.y) {\n";
                os << "            v0 = ScratchBuffer.Load4(base0 + " << off << "u);\n";
                os << "            v1 = ScratchBuffer.Load4(base1 + " << off << "u);\n";
                os << "        }\n";
            } else {
                os << "        uint4 v0 = ScratchBuffer.Load4(base0 + " << off << "u);\n";
                os << "        uint4 v1 = ScratchBuffer.Load4(base1 + " << off << "u);\n";
            }
            if (dy == 1 && dx == 1) os << "        skip0 = v0; skip1 = v1;\n";
            os << "        AccTap16(v0, " << (t * 16u) << "u, a0, a1, a2, a3);\n";
            os << "        AccTap16(v1, " << ((9u + t) * 16u) << "u, b0, b1, b2, b3);\n";
            os << "    }\n";
        }
    }
    os << "    const uint4 s1_0 = uint4(PackF4(a0,K1[0],D1[0]), PackF4(a1,K1[1],D1[1]), PackF4(a2,K1[2],D1[2]), PackF4(a3,K1[3],D1[3]));\n";
    os << "    const uint4 s1_1 = uint4(PackF4(b0,K1[4],D1[4]), PackF4(b1,K1[5],D1[5]), PackF4(b2,K1[6],D1[6]), PackF4(b3,K1[7],D1[7]));\n";
    os << "    const uint cRel = (y + 1u) * " << s64 << "u + (x + 1u) * 16u;\n";
    os << "    const uint4 in2 = ScratchBuffer.Load4(" << (bIn64 + 2u * pl64) << "u + cRel);\n";
    os << "    const uint4 in3 = ScratchBuffer.Load4(" << (bIn64 + 3u * pl64) << "u + cRel);\n";
    os << "    const uint4 h0 = Conv64to16W2(s1_0, s1_1, in2, in3, 0u,   0u);\n";
    os << "    const uint4 h1 = Conv64to16W2(s1_0, s1_1, in2, in3, 64u,  4u);\n";
    os << "    const uint4 h2 = Conv64to16W2(s1_0, s1_1, in2, in3, 128u, 8u);\n";
    os << "    const uint4 h3 = Conv64to16W2(s1_0, s1_1, in2, in3, 192u, 12u);\n";
    os << "    const uint4 h4 = Conv64to16W2(s1_0, s1_1, in2, in3, 256u, 16u);\n";
    os << "    const uint4 h5 = Conv64to16W2(s1_0, s1_1, in2, in3, 320u, 20u);\n";
    os << "    const uint4 h6 = Conv64to16W2(s1_0, s1_1, in2, in3, 384u, 24u);\n";
    os << "    const uint4 h7 = Conv64to16W2(s1_0, s1_1, in2, in3, 448u, 28u);\n";
    os << "    const uint4 r0 = Conv128to16W3(h0,h1,h2,h3,h4,h5,h6,h7, 0u,   0u,  skip0);\n";
    os << "    const uint4 r1 = Conv128to16W3(h0,h1,h2,h3,h4,h5,h6,h7, 128u, 4u,  skip1);\n";
    os << "    const uint4 r2 = Conv128to16W3(h0,h1,h2,h3,h4,h5,h6,h7, 256u, 8u,  in2);\n";
    os << "    const uint4 r3 = Conv128to16W3(h0,h1,h2,h3,h4,h5,h6,h7, 384u, 12u, in3);\n";
    os << "    const uint ox0 = x * 2u, oy0 = y * 2u;\n";
    for (int sp = 0; sp < 4; ++sp) {
        uint32_t dy = sp >> 1, dx = sp & 1;
        os << "    {\n";
        os << "        uint ox = ox0 + " << dx << "u, oy = oy0 + " << dy << "u;\n";
        if (halfWidth) {
            os << "        if (ox < outDim.x && oy < outDim.y) {\n";
        } else {
            os << "        if (ox < " << w32 << "u && oy < " << h32 << "u) {\n";
        }
        os << "            uint hrOff = (oy + 1u) * " << s32 << "u + (ox + 1u) * 16u;\n";
        os << "            uint4 e0 = ScratchBuffer.Load4(" << bEnc32 << "u + hrOff);\n";
        os << "            uint4 e1 = ScratchBuffer.Load4(" << (bEnc32 + pl32) << "u + hrOff);\n";
        os << "            ScratchBuffer.Store4(" << bOut32 << "u + hrOff, Conv64to16Up(r0,r1,r2,r3, " << (sp * 128u) << "u, 0u, e0));\n";
        os << "            ScratchBuffer.Store4(" << (bOut32 + pl32) << "u + hrOff, Conv64to16Up(r0,r1,r2,r3, " << (sp * 128u + 64u) << "u, 4u, e1));\n";
        os << "        }\n    }\n";
    }
    os << "}\n";
    return writeTextFile(outPath, os.str());
}

// ============================================================================
// 12. PASS 11 (32->64->32 Direct-Load Zero-Alloca + 2x2 Up + pass2 Skip)
//     Supports both RDNA 3 (64,1,1 + CsTensorSizes) and RDNA 2 Navi2 (8,4,1 2D dispatch)!
// ============================================================================
static inline bool generatePass11HLSL(const QuantBlock& qb, const QuantConv& qup, bool is1080p, const std::string& outPath, bool is2d8x4 = false, bool halfWidth = false) {
    uint32_t maxX = is1080p ? 479u : 959u, maxY = is1080p ? 269u : 539u;
    uint32_t w16 = is1080p ? 960u : 1920u, h16 = is1080p ? 540u : 1080u;
    uint32_t s16 = is1080p ? 15392u : 30752u, s32 = is1080p ? 7712u : 15392u;
    uint32_t bIn0 = is1080p ? 8342464u : 33273664u, bIn1 = is1080p ? 10440128u : 41616128u;
    uint32_t bOut16 = is1080p ? 12537792u : 49958592u;

    std::vector<uint32_t> w1Flat(144 * 4), w2Flat(128 * 4), w3Flat(128 * 4), wUpFlat(128 * 4);
    for (int t = 0; t < 9; ++t)
        for (int oc = 0; oc < 16; ++oc)
            pack16_s8(&qb.w1.wq[(t * 16 + oc) * 16], &w1Flat[(t * 16 + oc) * 4]);
    for (int oc = 0; oc < 64; ++oc)
        for (int ip = 0; ip < 2; ++ip)
            pack16_s8(&qb.w2.wq[oc * 32 + ip * 16], &w2Flat[(oc * 2 + ip) * 4]);
    for (int oc = 0; oc < 32; ++oc)
        for (int ip = 0; ip < 4; ++ip)
            pack16_s8(&qb.w3.wq[oc * 64 + ip * 16], &w3Flat[(oc * 4 + ip) * 4]);
    for (int sp = 0; sp < 4; ++sp)
        for (int oc = 0; oc < 16; ++oc)
            for (int ip = 0; ip < 2; ++ip)
                pack16_s8(&qup.wq[(sp * 16 + oc) * 32 + ip * 16], &wUpFlat[((sp * 16 + oc) * 2 + ip) * 4]);

    std::ostringstream os;
    os << "// NoExcuse-SR FP8-Derived pass11 (32ch ResBlock + 2x2 Up + pass2 Skip, bucket=" << (is1080p ? "A" : "B")
       << (is2d8x4 ? ", RDNA2 8x4" : ", RDNA3 64x1") << ")\n";
    if (!is2d8x4) os << "cbuffer CsTensorSizes : register(b0) { uint4 tensorSizes[17]; };\n";
    os << "RWByteAddressBuffer ScratchBuffer : register(u13);\n\n";
    emitConstU4Array(os, "W1", w1Flat);
    emitConstU4Array(os, "W2", w2Flat);
    emitConstU4Array(os, "W3", w3Flat);
    emitConstU4Array(os, "WUP", wUpFlat);
    emitConstF4Array(os, "K1", qb.w1.k); emitConstF4Array(os, "D1", qb.w1.d);
    emitConstF4Array(os, "K2", qb.w2.k); emitConstF4Array(os, "D2", qb.w2.d);
    emitConstF4Array(os, "K3", qb.w3.k); emitConstF4Array(os, "D3", qb.w3.d); emitConstF4Array(os, "KS", qb.w3.ks);
    emitConstF4Array(os, "KU", qup.k);   emitConstF4Array(os, "DU", qup.d);   emitConstF4Array(os, "KSU", qup.ks);

    os << R"HLSL(
int Dot16(uint4 v, uint4 w, int acc) {
    acc = dot4add_i8packed(v.x, w.x, acc);
    acc = dot4add_i8packed(v.y, w.y, acc);
    acc = dot4add_i8packed(v.z, w.z, acc);
    acc = dot4add_i8packed(v.w, w.w, acc);
    return acc;
}
uint PackF4(int4 a, float4 k, float4 d) {
    return uint(pack_clamp_s8(int4(round(float4(a) * k + d))));
}
uint PackResF4(uint skipPk, int4 a, float4 k, float4 d, float4 ks) {
    int4 s = unpack_s8s32(int8_t4_packed(skipPk));
    return uint(pack_clamp_s8(int4(round(float4(a) * k + float4(s) * ks + d))));
}
void AccTap16(uint4 v, uint wb, inout int4 a0, inout int4 a1, inout int4 a2, inout int4 a3) {
    a0.x = Dot16(v, W1[wb+0u], a0.x);  a0.y = Dot16(v, W1[wb+1u], a0.y);  a0.z = Dot16(v, W1[wb+2u], a0.z);  a0.w = Dot16(v, W1[wb+3u], a0.w);
    a1.x = Dot16(v, W1[wb+4u], a1.x);  a1.y = Dot16(v, W1[wb+5u], a1.y);  a1.z = Dot16(v, W1[wb+6u], a1.z);  a1.w = Dot16(v, W1[wb+7u], a1.w);
    a2.x = Dot16(v, W1[wb+8u], a2.x);  a2.y = Dot16(v, W1[wb+9u], a2.y);  a2.z = Dot16(v, W1[wb+10u], a2.z); a2.w = Dot16(v, W1[wb+11u], a2.w);
    a3.x = Dot16(v, W1[wb+12u], a3.x); a3.y = Dot16(v, W1[wb+13u], a3.y); a3.z = Dot16(v, W1[wb+14u], a3.z); a3.w = Dot16(v, W1[wb+15u], a3.w);
}
uint Conv32to4W2(uint4 v0, uint4 v1, uint wb, uint kb) {
    int4 a;
    a.x = Dot16(v1, W2[wb+1u], Dot16(v0, W2[wb+0u], 0));
    a.y = Dot16(v1, W2[wb+3u], Dot16(v0, W2[wb+2u], 0));
    a.z = Dot16(v1, W2[wb+5u], Dot16(v0, W2[wb+4u], 0));
    a.w = Dot16(v1, W2[wb+7u], Dot16(v0, W2[wb+6u], 0));
    return PackF4(a, K2[kb], D2[kb]);
}
uint Conv64to4W3(uint4 h0, uint4 h1, uint4 h2, uint4 h3, uint wb, uint kb, uint sk) {
    int4 a;
    a.x = Dot16(h3, W3[wb+3u],  Dot16(h2, W3[wb+2u],  Dot16(h1, W3[wb+1u],  Dot16(h0, W3[wb+0u], 0))));
    a.y = Dot16(h3, W3[wb+7u],  Dot16(h2, W3[wb+6u],  Dot16(h1, W3[wb+5u],  Dot16(h0, W3[wb+4u], 0))));
    a.z = Dot16(h3, W3[wb+11u], Dot16(h2, W3[wb+10u], Dot16(h1, W3[wb+9u],  Dot16(h0, W3[wb+8u], 0))));
    a.w = Dot16(h3, W3[wb+15u], Dot16(h2, W3[wb+14u], Dot16(h1, W3[wb+13u], Dot16(h0, W3[wb+12u], 0))));
    return PackResF4(sk, a, K3[kb], D3[kb], KS[kb]);
}
uint4 Conv32to16Up(uint4 r0, uint4 r1, uint wb, uint4 encSkip) {
    int4 a; uint4 o;
    a.x = Dot16(r1, WUP[wb+1u],  Dot16(r0, WUP[wb+0u], 0));
    a.y = Dot16(r1, WUP[wb+3u],  Dot16(r0, WUP[wb+2u], 0));
    a.z = Dot16(r1, WUP[wb+5u],  Dot16(r0, WUP[wb+4u], 0));
    a.w = Dot16(r1, WUP[wb+7u],  Dot16(r0, WUP[wb+6u], 0));
    o.x = PackResF4(encSkip.x, a, KU[0], DU[0], KSU[0]);
    a.x = Dot16(r1, WUP[wb+9u],  Dot16(r0, WUP[wb+8u], 0));
    a.y = Dot16(r1, WUP[wb+11u], Dot16(r0, WUP[wb+10u], 0));
    a.z = Dot16(r1, WUP[wb+13u], Dot16(r0, WUP[wb+12u], 0));
    a.w = Dot16(r1, WUP[wb+15u], Dot16(r0, WUP[wb+14u], 0));
    o.y = PackResF4(encSkip.y, a, KU[1], DU[1], KSU[1]);
    a.x = Dot16(r1, WUP[wb+17u], Dot16(r0, WUP[wb+16u], 0));
    a.y = Dot16(r1, WUP[wb+19u], Dot16(r0, WUP[wb+18u], 0));
    a.z = Dot16(r1, WUP[wb+21u], Dot16(r0, WUP[wb+20u], 0));
    a.w = Dot16(r1, WUP[wb+23u], Dot16(r0, WUP[wb+22u], 0));
    o.z = PackResF4(encSkip.z, a, KU[2], DU[2], KSU[2]);
    a.x = Dot16(r1, WUP[wb+25u], Dot16(r0, WUP[wb+24u], 0));
    a.y = Dot16(r1, WUP[wb+27u], Dot16(r0, WUP[wb+26u], 0));
    a.z = Dot16(r1, WUP[wb+29u], Dot16(r0, WUP[wb+28u], 0));
    a.w = Dot16(r1, WUP[wb+31u], Dot16(r0, WUP[wb+30u], 0));
    o.w = PackResF4(encSkip.w, a, KU[3], DU[3], KSU[3]);
    return o;
}
)HLSL";

    if (is2d8x4) {
        os << "\n[WaveSize(32)]\n[numthreads(8, 4, 1)]\nvoid fsr4_model_v07_fp8_no_scale_pass11(uint3 dtid : SV_DispatchThreadID) {\n";
        os << "    const uint x = dtid.x, y = dtid.y;\n";
        os << "    if (x > " << maxX << "u || y > " << maxY << "u) return;\n";
        if (halfWidth) {
            os << "    const uint2 outDim = ScratchBuffer.Load2(0u);\n";
            os << "    const uint2 dim = (outDim + 1u) >> 1u;\n";
            os << "    if (x >= dim.x || y >= dim.y) return;\n";
        }
    } else {
        os << "\n[WaveSize(64)]\n[numthreads(64, 1, 1)]\nvoid fsr4_model_v07_fp8_no_scale_pass11(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {\n";
        os << "    const uint x = gid.x * 64u + gtid, y = gid.y;\n";
        os << "    if (x > " << maxX << "u || y > " << maxY << "u) return;\n";
        if (halfWidth) {
            os << "    const uint2 outDim = ScratchBuffer.Load2(0u);\n";
            os << "    const uint2 dim = (outDim + 1u) >> 1u;\n";
        } else {
            os << "    const uint2 dim = tensorSizes[11].xy;\n";
        }
        os << "    if (x >= dim.x || y >= dim.y) return;\n";
    }
    os << "    int4 a0 = int4(0,0,0,0), a1 = int4(0,0,0,0), a2 = int4(0,0,0,0), a3 = int4(0,0,0,0);\n";
    os << "    uint4 skip0 = uint4(0,0,0,0);\n";
    os << "    const uint base0 = " << bIn0 << "u + y * " << s32 << "u + x * 16u;\n";
    for (int dy = 0; dy < 3; ++dy) {
        for (int dx = 0; dx < 3; ++dx) {
            uint32_t off = dy * s32 + dx * 16u;
            uint32_t t = dy * 3 + dx;
            if (halfWidth && !(dy == 1 && dx == 1)) {
                os << "    {\n        uint4 v = uint4(0u, 0u, 0u, 0u);\n";
                os << "        if (uint(int(x) + " << (dx - 1) << ") < dim.x && uint(int(y) + " << (dy - 1) << ") < dim.y)\n";
                os << "            v = ScratchBuffer.Load4(base0 + " << off << "u);\n";
            } else {
                os << "    {\n        uint4 v = ScratchBuffer.Load4(base0 + " << off << "u);\n";
            }
            if (dy == 1 && dx == 1) os << "        skip0 = v;\n";
            os << "        AccTap16(v, " << (t * 16u) << "u, a0, a1, a2, a3);\n    }\n";
        }
    }
    os << "    const uint4 s1 = uint4(PackF4(a0, K1[0], D1[0]), PackF4(a1, K1[1], D1[1]), PackF4(a2, K1[2], D1[2]), PackF4(a3, K1[3], D1[3]));\n";
    os << "    const uint4 in1 = ScratchBuffer.Load4(" << bIn1 << "u + (y + 1u) * " << s32 << "u + (x + 1u) * 16u);\n";
    os << "    const uint4 h0 = uint4(Conv32to4W2(s1,in1,0u,0u),  Conv32to4W2(s1,in1,8u,1u),  Conv32to4W2(s1,in1,16u,2u),  Conv32to4W2(s1,in1,24u,3u));\n";
    os << "    const uint4 h1 = uint4(Conv32to4W2(s1,in1,32u,4u), Conv32to4W2(s1,in1,40u,5u), Conv32to4W2(s1,in1,48u,6u),  Conv32to4W2(s1,in1,56u,7u));\n";
    os << "    const uint4 h2 = uint4(Conv32to4W2(s1,in1,64u,8u), Conv32to4W2(s1,in1,72u,9u), Conv32to4W2(s1,in1,80u,10u), Conv32to4W2(s1,in1,88u,11u));\n";
    os << "    const uint4 h3 = uint4(Conv32to4W2(s1,in1,96u,12u),Conv32to4W2(s1,in1,104u,13u),Conv32to4W2(s1,in1,112u,14u),Conv32to4W2(s1,in1,120u,15u));\n";
    os << "    const uint4 r0 = uint4(Conv64to4W3(h0,h1,h2,h3,0u,0u,skip0.x), Conv64to4W3(h0,h1,h2,h3,16u,1u,skip0.y), Conv64to4W3(h0,h1,h2,h3,32u,2u,skip0.z), Conv64to4W3(h0,h1,h2,h3,48u,3u,skip0.w));\n";
    os << "    const uint4 r1 = uint4(Conv64to4W3(h0,h1,h2,h3,64u,4u,in1.x),  Conv64to4W3(h0,h1,h2,h3,80u,5u,in1.y),  Conv64to4W3(h0,h1,h2,h3,96u,6u,in1.z),  Conv64to4W3(h0,h1,h2,h3,112u,7u,in1.w));\n";
    os << "    const uint ox0 = x * 2u, oy0 = y * 2u;\n";
    os << "    const uint hrRow0 = (oy0 + 1u) * " << s16 << "u + (ox0 + 1u) * 16u;\n";
    os << "    const uint hrRow1 = hrRow0 + " << s16 << "u;\n";
    if (halfWidth) {
        os << "    if (oy0 < outDim.y) {\n        uint4 e0 = ScratchBuffer.Load4(hrRow0), e1 = ((ox0 + 1u) < outDim.x) ? ScratchBuffer.Load4(hrRow0 + 16u) : uint4(0u,0u,0u,0u);\n";
        os << "        uint4 o0 = Conv32to16Up(r0, r1, 0u, e0), o1 = Conv32to16Up(r0, r1, 32u, e1);\n";
        os << "        if (ox0 < outDim.x) ScratchBuffer.Store4(" << bOut16 << "u + hrRow0, o0); if ((ox0 + 1u) < outDim.x) ScratchBuffer.Store4(" << bOut16 << "u + hrRow0 + 16u, o1);\n    }\n";
        os << "    if ((oy0 + 1u) < outDim.y) {\n        uint4 e0 = ScratchBuffer.Load4(hrRow1), e1 = ((ox0 + 1u) < outDim.x) ? ScratchBuffer.Load4(hrRow1 + 16u) : uint4(0u,0u,0u,0u);\n";
        os << "        uint4 o0 = Conv32to16Up(r0, r1, 64u, e0), o1 = Conv32to16Up(r0, r1, 96u, e1);\n";
        os << "        if (ox0 < outDim.x) ScratchBuffer.Store4(" << bOut16 << "u + hrRow1, o0); if ((ox0 + 1u) < outDim.x) ScratchBuffer.Store4(" << bOut16 << "u + hrRow1 + 16u, o1);\n    }\n}\n";
    } else {
        os << "    {\n        uint4 e0 = ScratchBuffer.Load4(hrRow0), e1 = ScratchBuffer.Load4(hrRow0 + 16u);\n";
        os << "        uint4 o0 = Conv32to16Up(r0, r1, 0u, e0), o1 = Conv32to16Up(r0, r1, 32u, e1);\n";
        os << "        if (oy0 < " << h16 << "u) { if (ox0 < " << w16 << "u) ScratchBuffer.Store4(" << bOut16 << "u + hrRow0, o0); if ((ox0 + 1u) < " << w16 << "u) ScratchBuffer.Store4(" << bOut16 << "u + hrRow0 + 16u, o1); }\n    }\n";
        os << "    {\n        uint4 e0 = ScratchBuffer.Load4(hrRow1), e1 = ScratchBuffer.Load4(hrRow1 + 16u);\n";
        os << "        uint4 o0 = Conv32to16Up(r0, r1, 64u, e0), o1 = Conv32to16Up(r0, r1, 96u, e1);\n";
        os << "        if ((oy0 + 1u) < " << h16 << "u) { if (ox0 < " << w16 << "u) ScratchBuffer.Store4(" << bOut16 << "u + hrRow1, o0); if ((ox0 + 1u) < " << w16 << "u) ScratchBuffer.Store4(" << bOut16 << "u + hrRow1 + 16u, o1); }\n    }\n}\n";
    }
    return writeTextFile(outPath, os.str());
}

// ============================================================================
// 13. POSTPASS (Wave32 Hardware INT8 WMMA v5 + 9 KB AoS LDS + ReLU-256 + Folded exp2)
// ============================================================================
static inline bool generatePostpassHLSL(const NoExcuseModel& nm, const PassLayout& pl, const std::string& outPath, uint32_t inBaseOverride = 0u) {
    std::vector<uint32_t> wFlat(15 * 16 * 4);
    int m = 0;
    uint32_t tmp[4];
    for (int t = 0; t < 9; ++t, ++m)
        for (int r = 0; r < 16; ++r)
            pack16_s8(&nm.pp.w1.wq[(t * 16 + r) * 16], &wFlat[(m * 16 + r) * 4]);
    for (int h = 0; h < 2; ++h, ++m)
        for (int r = 0; r < 16; ++r) {
            pack16_s8(&nm.pp.w2.wq[(h * 16 + r) * 16], tmp);
            permuteEvenOdd16(tmp, &wFlat[(m * 16 + r) * 4]);
        }
    for (int ih = 0; ih < 2; ++ih, ++m)
        for (int r = 0; r < 16; ++r) {
            pack16_s8(&nm.pp.w3.wq[r * 32 + ih * 16], tmp);
            permuteEvenOdd16(tmp, &wFlat[(m * 16 + r) * 4]);
        }
    for (int h = 0; h < 2; ++h, ++m)
        for (int r = 0; r < 16; ++r)
            pack16_s8(&nm.pp_w4.wq[(h * 16 + r) * 16], &wFlat[(m * 16 + r) * 4]);

    // Even/Odd ordered K1, D1, K2a, D2a, K2b, D2b for WMMA halfWave!
    auto packEO = [](const std::vector<float>& src, int off) {
        std::vector<float> eo(16);
        for (int i = 0; i < 8; ++i) { eo[i] = src[off + i*2]; eo[8+i] = src[off + i*2 + 1]; }
        return eo;
    };
    auto k1EO  = packEO(nm.pp.w1.k, 0),  d1EO  = packEO(nm.pp.w1.d, 0);
    auto k2aEO = packEO(nm.pp.w2.k, 0),  d2aEO = packEO(nm.pp.w2.d, 0);
    auto k2bEO = packEO(nm.pp.w2.k, 16), d2bEO = packEO(nm.pp.w2.d, 16);

    // K4_REC[4], D4_REC[4], K4_KER[4], D4_KER[4] (already pre-multiplied by K_NEG / K_POS2!)
    std::vector<float> k4Rec(16), d4Rec(16), k4Ker(16), d4Ker(16);
    for (int sp = 0; sp < 4; ++sp) {
        for (int i = 0; i < 4; ++i) {
            k4Rec[sp*4 + i] = nm.pp_w4.k[sp*8 + i];
            d4Rec[sp*4 + i] = nm.pp_w4.d[sp*8 + i];
            k4Ker[sp*4 + i] = nm.pp_w4.k[sp*8 + 4 + i];
            d4Ker[sp*4 + i] = nm.pp_w4.d[sp*8 + 4 + i];
        }
    }

    std::ostringstream os;
    os << "// NoExcuse-SR Wave32 Hardware INT8 WMMA v5 postpass (rowStride=" << pl.rowStride << ")\n";
    os << R"HLSL(cbuffer MLSR_Optimized_Constants : register(b1) {
    float2 inv_size;
    float2 scale;
    float2 inv_scale;
    float2 jitter;
    float2 mv_scale;
    float2 tex_size;
    float2 max_renderSize;
    float2 fMotionVectorJitterCancellation;
    uint   width;
    uint   height;
    uint   reset;
    uint   width_lr;
    uint   height_lr;
    float  preExposure;
    float  previous_preExposure;
    uint   rcas_enabled;
    float  rcas_sharpness;
    float  pad;
};

Texture2D<float3>   r_input_color           : register(t3);
Texture2D<half3>    r_reprojected_color     : register(t9);
)HLSL";
    if (pl.useInputExposure) {
        os << "Texture2D<float>    r_input_exposure        : register(t6);\n";
        os << "RWTexture2D<float>  rw_auto_exposure_texture: register(u9);\n";
    } else if (pl.colorSpace == 0) {
        os << "Texture2D<float>    r_auto_exposure_texture : register(t17);\n";
    }
    os << R"HLSL(RWByteAddressBuffer ScratchBuffer           : register(u13);
RWTexture2D<float3> rw_history_color        : register(u1);
RWTexture2D<float3> rw_mlsr_output_color    : register(u2);
RWTexture2D<half4>  rw_recurrent_0          : register(u6);
RWByteAddressBuffer AmdExtD3DShaderIntrinsicsUAV : register(u0, space2147420894);

groupshared uint sMem[3504];

)HLSL";
    emitConstU4Array(os, "W_ALL4", wFlat);

    auto emitPackEOFn = [&](const char* fnName, const std::vector<float>& kEO, const std::vector<float>& dEO) {
        os << "uint4 " << fnName << "(Acc16 a, uint lane, uint halfW) {\n";
        os << "    float4 k0, k1, d0, d1;\n";
        os << "    if (halfW == 0u) {\n";
        os << "        k0 = " << f4Lit(kEO[0],kEO[1],kEO[2],kEO[3])   << "; k1 = " << f4Lit(kEO[4],kEO[5],kEO[6],kEO[7])   << ";\n";
        os << "        d0 = " << f4Lit(dEO[0],dEO[1],dEO[2],dEO[3])   << "; d1 = " << f4Lit(dEO[4],dEO[5],dEO[6],dEO[7])   << ";\n";
        os << "    } else {\n";
        os << "        k0 = " << f4Lit(kEO[8],kEO[9],kEO[10],kEO[11]) << "; k1 = " << f4Lit(kEO[12],kEO[13],kEO[14],kEO[15]) << ";\n";
        os << "        d0 = " << f4Lit(dEO[8],dEO[9],dEO[10],dEO[11]) << "; d1 = " << f4Lit(dEO[12],dEO[13],dEO[14],dEO[15]) << ";\n";
        os << "    }\n";
        os << "    uint p0 = uint(pack_clamp_s8(int4(round(float4(a.r0,a.r1,a.r2,a.r3) * k0 + d0))));\n";
        os << "    uint p1 = uint(pack_clamp_s8(int4(round(float4(a.r4,a.r5,a.r6,a.r7) * k1 + d1))));\n";
        os << "    uint peer = lane ^ 16u;\n";
        os << "    uint q0 = WaveReadLaneAt(p0, peer);\n";
        os << "    uint q1 = WaveReadLaneAt(p1, peer);\n";
        os << "    return (halfW == 0u) ? uint4(p0, p1, q0, q1) : uint4(q0, q1, p0, p1);\n";
        os << "}\n";
    };
    emitConstF4Array(os, "K3_N",   nm.pp.w3.k); emitConstF4Array(os, "D3_N", nm.pp.w3.d); emitConstF4Array(os, "KS3_N", nm.pp.w3.ks);
    emitConstF4Array(os, "K4_REC", k4Rec); emitConstF4Array(os, "D4_REC", d4Rec);
    emitConstF4Array(os, "K4_KER", k4Ker); emitConstF4Array(os, "D4_KER", d4Ker);

    os << R"HLSL(
uint AmdExtOp(uint op, uint a, uint b) {
    uint prev;
    AmdExtD3DShaderIntrinsicsUAV.InterlockedCompareExchange(op, a, b, prev);
    return prev;
}
struct Acc16 { int r0, r1, r2, r3, r4, r5, r6, r7; };
Acc16 ZeroAcc() { Acc16 a = {0,0,0,0,0,0,0,0}; return a; }
Acc16 WmmaI8(uint4 a, uint4 b, Acc16 c) {
    AmdExtOp(0x50010028u, a.x, a.y); AmdExtOp(0x50010128u, a.z, a.w);
    AmdExtOp(0x50020028u, b.x, b.y); AmdExtOp(0x50020128u, b.z, b.w);
    AmdExtOp(0x50030028u, asuint(c.r0), asuint(c.r1)); AmdExtOp(0x50030128u, asuint(c.r2), asuint(c.r3));
    AmdExtOp(0x50031028u, asuint(c.r4), asuint(c.r5)); AmdExtOp(0x50031128u, asuint(c.r6), asuint(c.r7));
    AmdExtOp(0x51000C28u, 0u, 0u);
    Acc16 o;
    o.r0 = asint(AmdExtOp(0x52000028u, 0u, 0u)); o.r1 = asint(AmdExtOp(0x52000128u, 0u, 0u));
    o.r2 = asint(AmdExtOp(0x52000228u, 0u, 0u)); o.r3 = asint(AmdExtOp(0x52000328u, 0u, 0u));
    o.r4 = asint(AmdExtOp(0x52001028u, 0u, 0u)); o.r5 = asint(AmdExtOp(0x52001128u, 0u, 0u));
    o.r6 = asint(AmdExtOp(0x52001228u, 0u, 0u)); o.r7 = asint(AmdExtOp(0x52001328u, 0u, 0u));
    return o;
}
)HLSL";
    emitPackEOFn("PackS1",  k1EO,  d1EO);
    emitPackEOFn("PackS2a", k2aEO, d2aEO);
    emitPackEOFn("PackS2b", k2bEO, d2bEO);
    os << R"HLSL(
uint PackResF4(uint skipPk, int a0, int a1, int a2, int a3, float4 k, float4 d, float4 ks) {
    int4 s = unpack_s8s32(int8_t4_packed(skipPk));
    return uint(pack_clamp_s8(int4(round(float4(a0,a1,a2,a3) * k + float4(s) * ks + d))));
}
uint4 LoadW(uint matIdx, uint lane16) {
    uint base = 1296u + (matIdx * 16u + lane16) * 4u;
    return uint4(sMem[base + 0u], sMem[base + 1u], sMem[base + 2u], sMem[base + 3u]);
}
void LoadScratchElem(uint idx, uint gx16, uint gy16, int halfW, int halfH) {
    uint ty = idx / 18u;
    uint tx = idx - ty * 18u;
    int sx = int(gx16) + int(tx) - 1;
    int sy = int(gy16) + int(ty) - 1;
    uint4 v = uint4(0u, 0u, 0u, 0u);
    if (sx >= 0 && sx < halfW && sy >= 0 && sy < halfH) {
        v = ScratchBuffer.Load4()HLSL" << inBaseOverride << R"HLSL(u + uint(sy + 1) * )HLSL" << pl.rowStride << R"HLSL(u + uint(sx + 1) * 16u);
    }
    uint b = idx * 4u;
    sMem[b + 0u] = v.x; sMem[b + 1u] = v.y; sMem[b + 2u] = v.z; sMem[b + 3u] = v.w;
}

[WaveSize(32)]
[numthreads(256, 1, 1)]
void fsr4_model_v07_fp8_no_scale_postpass(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {
)HLSL";
    if (pl.useInputExposure) {
        os << "    if ((gid.x | gid.y | gtid) == 0u) {\n"
           << "        float rawE0 = r_input_exposure.Load(int3(0, 0, 0));\n"
           << "        rw_auto_exposure_texture[uint2(1, 0)] = (rawE0 == 0.0f) ? 1.0f : rawE0;\n"
           << "    }\n";
    }
    os << R"HLSL(    const uint halfW = uint(int(width) / 2);
    const uint halfH = uint(int(height) / 2);
    const uint lx = gtid & 15u, ly = gtid >> 4;
    const uint hx = gid.x * 16u + lx, hy = gid.y * 16u + ly;

    LoadScratchElem(gtid, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));
    if (gtid < 68u) LoadScratchElem(gtid + 256u, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));
    if (gtid < 240u) {
        uint4 wv = W_ALL4[gtid];
        uint wb = 1296u + gtid * 4u;
        sMem[wb + 0u] = wv.x; sMem[wb + 1u] = wv.y; sMem[wb + 2u] = wv.z; sMem[wb + 3u] = wv.w;
    }
    GroupMemoryBarrierWithGroupSync();

    const uint waveRow0 = (gtid >> 5) * 2u;
    const uint lane = gtid & 31u, lane16 = lane & 15u, halfWave = lane >> 4, peer = lane ^ 16u;
    const uint hb = halfWave * 2u;

    Acc16 a1_r0 = ZeroAcc(), a1_r1 = ZeroAcc();
    [unroll] for (uint dy = 0u; dy < 3u; ++dy) {
        [unroll] for (uint dx = 0u; dx < 3u; ++dx) {
            uint4 w = LoadW(dy * 3u + dx, lane16);
            uint i0 = ((waveRow0 + dy) * 18u + (lane16 + dx)) * 4u;
            uint i1 = i0 + 72u;
            uint4 b0 = uint4(sMem[i0], sMem[i0+1u], sMem[i0+2u], sMem[i0+3u]);
            uint4 b1 = uint4(sMem[i1], sMem[i1+1u], sMem[i1+2u], sMem[i1+3u]);
            a1_r0 = WmmaI8(w, b0, a1_r0);
            a1_r1 = WmmaI8(w, b1, a1_r1);
        }
    }
    uint4 s1_r0 = PackS1(a1_r0, lane, halfWave);
    uint4 s1_r1 = PackS1(a1_r1, lane, halfWave);

    uint4 w9  = LoadW(9u, lane16);
    Acc16 h0_r0 = WmmaI8(w9, s1_r0, ZeroAcc()), h0_r1 = WmmaI8(w9, s1_r1, ZeroAcc());
    uint4 s2a_r0 = PackS2a(h0_r0, lane, halfWave);
    uint4 s2a_r1 = PackS2a(h0_r1, lane, halfWave);

    uint4 w11 = LoadW(11u, lane16);
    Acc16 a3_r0 = WmmaI8(w11, s2a_r0, ZeroAcc()), a3_r1 = WmmaI8(w11, s2a_r1, ZeroAcc());

    uint4 w10 = LoadW(10u, lane16);
    Acc16 h1_r0 = WmmaI8(w10, s1_r0, ZeroAcc()), h1_r1 = WmmaI8(w10, s1_r1, ZeroAcc());
    uint4 s2b_r0 = PackS2b(h1_r0, lane, halfWave);
    uint4 s2b_r1 = PackS2b(h1_r1, lane, halfWave);

    uint4 w12 = LoadW(12u, lane16);
    a3_r0 = WmmaI8(w12, s2b_r0, a3_r0);
    a3_r1 = WmmaI8(w12, s2b_r1, a3_r1);

    Acc16 s3Src; if (halfWave == 0u) s3Src = a3_r1; else s3Src = a3_r0;
    int p0 = WaveReadLaneAt(s3Src.r0, peer), p1 = WaveReadLaneAt(s3Src.r1, peer);
    int p2 = WaveReadLaneAt(s3Src.r2, peer), p3 = WaveReadLaneAt(s3Src.r3, peer);
    int p4 = WaveReadLaneAt(s3Src.r4, peer), p5 = WaveReadLaneAt(s3Src.r5, peer);
    int p6 = WaveReadLaneAt(s3Src.r6, peer), p7 = WaveReadLaneAt(s3Src.r7, peer);
    Acc16 ev3, od3;
    if (halfWave == 0u) {
        ev3 = a3_r0; od3.r0=p0; od3.r1=p1; od3.r2=p2; od3.r3=p3; od3.r4=p4; od3.r5=p5; od3.r6=p6; od3.r7=p7;
    } else {
        od3 = a3_r1; ev3.r0=p0; ev3.r1=p1; ev3.r2=p2; ev3.r3=p3; ev3.r4=p4; ev3.r5=p5; ev3.r6=p6; ev3.r7=p7;
    }

    uint cLi = ((ly + 1u) * 18u + (lx + 1u)) * 4u;
    uint4 myS3 = uint4(
        PackResF4(sMem[cLi + 0u], ev3.r0, od3.r0, ev3.r1, od3.r1, K3_N[0], D3_N[0], KS3_N[0]),
        PackResF4(sMem[cLi + 1u], ev3.r2, od3.r2, ev3.r3, od3.r3, K3_N[1], D3_N[1], KS3_N[1]),
        PackResF4(sMem[cLi + 2u], ev3.r4, od3.r4, ev3.r5, od3.r5, K3_N[2], D3_N[2], KS3_N[2]),
        PackResF4(sMem[cLi + 3u], ev3.r6, od3.r6, ev3.r7, od3.r7, K3_N[3], D3_N[3], KS3_N[3]));

    uint4 s3_r0 = uint4(WaveReadLaneAt(myS3.x, lane16), WaveReadLaneAt(myS3.y, lane16),
                        WaveReadLaneAt(myS3.z, lane16), WaveReadLaneAt(myS3.w, lane16));
    uint4 s3_r1 = uint4(WaveReadLaneAt(myS3.x, 16u + lane16), WaveReadLaneAt(myS3.y, 16u + lane16),
                        WaveReadLaneAt(myS3.z, 16u + lane16), WaveReadLaneAt(myS3.w, 16u + lane16));

    uint4 w13 = LoadW(13u, lane16);
    Acc16 f0_r0 = WmmaI8(w13, s3_r0, ZeroAcc()), f0_r1 = WmmaI8(w13, s3_r1, ZeroAcc());
    uint4 w14 = LoadW(14u, lane16);
    Acc16 f1_r0 = WmmaI8(w14, s3_r0, ZeroAcc()), f1_r1 = WmmaI8(w14, s3_r1, ZeroAcc());

    Acc16 f0Src; if (halfWave == 0u) f0Src = f0_r1; else f0Src = f0_r0;
    Acc16 f1Src; if (halfWave == 0u) f1Src = f1_r1; else f1Src = f1_r0;
    int q0 = WaveReadLaneAt(f0Src.r0, peer), q1 = WaveReadLaneAt(f0Src.r1, peer);
    int q2 = WaveReadLaneAt(f0Src.r2, peer), q3 = WaveReadLaneAt(f0Src.r3, peer);
    int q4 = WaveReadLaneAt(f0Src.r4, peer), q5 = WaveReadLaneAt(f0Src.r5, peer);
    int q6 = WaveReadLaneAt(f0Src.r6, peer), q7 = WaveReadLaneAt(f0Src.r7, peer);
    int r0 = WaveReadLaneAt(f1Src.r0, peer), r1 = WaveReadLaneAt(f1Src.r1, peer);
    int r2 = WaveReadLaneAt(f1Src.r2, peer), r3 = WaveReadLaneAt(f1Src.r3, peer);
    int r4 = WaveReadLaneAt(f1Src.r4, peer), r5 = WaveReadLaneAt(f1Src.r5, peer);
    int r6 = WaveReadLaneAt(f1Src.r6, peer), r7 = WaveReadLaneAt(f1Src.r7, peer);

    float4 spRec[4], spKer[4];
    if (halfWave == 0u) {
        spRec[0] = float4(f0_r0.r0, q0, f0_r0.r1, q1) * K4_REC[0] + D4_REC[0];
        spKer[0] = float4(f0_r0.r2, q2, f0_r0.r3, q3) * K4_KER[0] + D4_KER[0];
        spRec[1] = float4(f0_r0.r4, q4, f0_r0.r5, q5) * K4_REC[1] + D4_REC[1];
        spKer[1] = float4(f0_r0.r6, q6, f0_r0.r7, q7) * K4_KER[1] + D4_KER[1];
        spRec[2] = float4(f1_r0.r0, r0, f1_r0.r1, r1) * K4_REC[2] + D4_REC[2];
        spKer[2] = float4(f1_r0.r2, r2, f1_r0.r3, r3) * K4_KER[2] + D4_KER[2];
        spRec[3] = float4(f1_r0.r4, r4, f1_r0.r5, r5) * K4_REC[3] + D4_REC[3];
        spKer[3] = float4(f1_r0.r6, r6, f1_r0.r7, r7) * K4_KER[3] + D4_KER[3];
    } else {
        spRec[0] = float4(q0, f0_r1.r0, q1, f0_r1.r1) * K4_REC[0] + D4_REC[0];
        spKer[0] = float4(q2, f0_r1.r2, q3, f0_r1.r3) * K4_KER[0] + D4_KER[0];
        spRec[1] = float4(q4, f0_r1.r4, q5, f0_r1.r5) * K4_REC[1] + D4_REC[1];
        spKer[1] = float4(q6, f0_r1.r6, q7, f0_r1.r7) * K4_KER[1] + D4_KER[1];
        spRec[2] = float4(r0, f1_r1.r0, r1, f1_r1.r1) * K4_REC[2] + D4_REC[2];
        spKer[2] = float4(r2, f1_r1.r2, r3, f1_r1.r3) * K4_KER[2] + D4_KER[2];
        spRec[3] = float4(r4, f1_r1.r4, r5, f1_r1.r5) * K4_REC[3] + D4_REC[3];
        spKer[3] = float4(r6, f1_r1.r6, r7, f1_r1.r7) * K4_KER[3] + D4_KER[3];
    }

)HLSL";
    if (pl.colorSpace == 0) {
        if (pl.useInputExposure) {
            os << "    float rawExp    = r_input_exposure.Load(int3(0, 0, 0));\n"
               << "    float expGain   = ((rawExp == 0.0f) ? 1.0f : rawExp) / preExposure;\n"
               << "    float exp150    = expGain * 150.0f;\n"
               << "    float invExp150 = asfloat(0x3BDA740Eu) / expGain;\n";
        } else {
            os << "    float expGain   = r_auto_exposure_texture.Load(int3(0, 0, 0)) / preExposure;\n"
               << "    float exp150    = expGain * 150.0f;\n"
               << "    float invExp150 = asfloat(0x3BDA740Eu) / expGain;\n";
        }
    } else if (pl.colorSpace == 2 || pl.colorSpace == 3) {
        os << "    float invExp150 = asfloat(0x3BDA740Eu);\n";
    }
    os << R"HLSL(    const float K_LOG_SCALE = asfloat(0x3DA6A830u);
    const float K_GAUSS     = asfloat(0xC050FDD8u);
    const float K_INV_LOG   = asfloat(0x41449E88u);

    int ox0 = int(gid.x * 32u), oy0 = int(gid.y * 32u);
    int lrMinX = int(round((float(ox0) + 0.5f) * inv_scale.x + (jitter.x - 0.5f))) - 1;
    int lrMinY = int(round((float(oy0) + 0.5f) * inv_scale.y + (jitter.y - 0.5f))) - 1;
    int lrMaxX = int(round((float(ox0 + 31) + 0.5f) * inv_scale.x + (jitter.x - 0.5f))) + 1;
    int lrMaxY = int(round((float(oy0 + 31) + 0.5f) * inv_scale.y + (jitter.y - 0.5f))) + 1;
    int lrW = lrMaxX - lrMinX + 1, lrH = lrMaxY - lrMinY + 1, totLr = lrW * lrH;
    bool useColorLds = (lrW > 0 && lrH > 0 && totLr <= 768);

    GroupMemoryBarrierWithGroupSync();
    if (useColorLds) {
        int maxLrX = int(width_lr) - 1, maxLrY = int(height_lr) - 1;
        for (int idx = int(gtid); idx < totLr; idx += 256) {
            int cy = idx / lrW, cx = idx - cy * lrW;
            int sx = clamp(lrMinX + cx, 0, maxLrX), sy = clamp(lrMinY + cy, 0, maxLrY);
            float3 rawC = r_input_color.Load(int3(sx, sy, 0));
)HLSL";
    if (pl.colorSpace == 1) {
        os << "            float3 tc = rawC;\n";
    } else if (pl.colorSpace == 2) {
        os << "            float3 linHi = exp2(log2(max((rawC + 0.055f) * (1.0f / 1.055f), 1e-7f)) * 2.4f);\n"
           << "            float3 linLo = rawC * (1.0f / 12.92f);\n"
           << "            float3 linC  = float3(rawC.x < 0.04045f ? linLo.x : linHi.x, rawC.y < 0.04045f ? linLo.y : linHi.y, rawC.z < 0.04045f ? linLo.z : linHi.z);\n"
           << "            float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else if (pl.colorSpace == 3) {
        os << "            float3 pqP  = exp2(log2(max(saturate(rawC), 1e-7f)) * (1.0f / 78.84375f));\n"
           << "            float3 linC = max(exp2(log2(max(max(pqP - 0.8359375f, 0.0f) / max(18.8515625f - 18.6875f * pqP, 1e-7f), 1e-7f)) * (1.0f / 0.1593017578125f)) * (10000.0f / 300.0f), 0.0f);\n"
           << "            float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else {
        os << "            float3 tc = max(log2(rawC * exp150 + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    }
    os << R"HLSL(            int b = idx * 3;
            sMem[b + 0] = asuint(tc.x); sMem[b + 1] = asuint(tc.y); sMem[b + 2] = asuint(tc.z);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (hx >= halfW || hy >= halfH) return;
    int maxLrX = int(width_lr) - 1, maxLrY = int(height_lr) - 1;

    if (useColorLds) {
        [unroll] for (uint sp = 0u; sp < 4u; ++sp) {
            uint ox = (hx << 1) | (sp & 1u), oy = (hy << 1) | (sp >> 1);
            rw_recurrent_0[uint2(ox, oy)] = half4(1.0f / (exp2(spRec[sp]) + 1.0f));

            float4 kp = spKer[sp];
            float e2  = exp2(kp.x);
            float rho = (e2 - 1.0f) / (e2 + 1.0f);
            float gx  = 2.0f / (exp2(kp.y) + 1.0f);
            float gy  = 2.0f / (exp2(kp.z) + 1.0f);
            float gx2 = (gx * gx) * K_GAUSS, gy2 = (gy * gy) * K_GAUSS;
            float cxy = ((rho * 2.0f) * gx * gy) * K_GAUSS;

            float cx = (float(ox) + 0.5f) * inv_scale.x + (jitter.x - 0.5f);
            float cy = (float(oy) + 0.5f) * inv_scale.y + (jitter.y - 0.5f);
            int ix = int(round(cx)), iy = int(round(cy));
            float fx0 = (float(uint(ix - 1)) - cx) * scale.x;
            float fx1 = (float(uint(ix    )) - cx) * scale.x;
            float fx2 = (float(uint(ix + 1)) - cx) * scale.x;
            float fx0_g = fx0 * gx2, fx1_g = fx1 * gx2, fx2_g = fx2 * gx2;

            float3 sumC = float3(0.0f, 0.0f, 0.0f);
            float  sumW = 0.0f;
            int rowBase = (iy - 1 - lrMinY) * lrW + (ix - 1 - lrMinX);
            [unroll] for (int ky = -1; ky <= 1; ++ky) {
                float fy = (float(uint(iy + ky)) - cy) * scale.y;
                float fy_cxy = fy * cxy, fy2_g = (fy * fy) * gy2;
                int li = rowBase * 3;
                float w0 = exp2((fy_cxy + fx0_g) * fx0 + fy2_g);
                float3 c0 = float3(asfloat(sMem[li]), asfloat(sMem[li+1]), asfloat(sMem[li+2]));
                float w1 = exp2((fy_cxy + fx1_g) * fx1 + fy2_g);
                float3 c1 = float3(asfloat(sMem[li+3]), asfloat(sMem[li+4]), asfloat(sMem[li+5]));
                float w2 = exp2((fy_cxy + fx2_g) * fx2 + fy2_g);
                float3 c2 = float3(asfloat(sMem[li+6]), asfloat(sMem[li+7]), asfloat(sMem[li+8]));
                sumC += c0 * w0 + c1 * w1 + c2 * w2;
                sumW += w0 + w1 + w2;
                rowBase += lrW;
            }
            float3 upC = sumC * (1.0f / sumW);
            float alpha = 1.0f / (exp2(kp.w) + 1.0f);
            float3 repC = float3(r_reprojected_color.Load(int3(ox, oy, 0)));
            float3 histC = repC * alpha + (1.0f - alpha) * upC;
            rw_history_color[uint2(ox, oy)] = histC;
            float3 outC = histC;
)HLSL";
    if (pl.colorSpace == 0) {
        os << "            if (rcas_enabled == 0u) outC = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n";
    } else if (pl.colorSpace == 2) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 srHi = 1.055f * exp2(log2(max(linO, 1e-7f)) * (1.0f / 2.4f)) - 0.055f;\n"
           << "                float3 srLo = linO * 12.92f;\n"
           << "                outC = float3(linO.x < 0.0031308f ? srLo.x : srHi.x, linO.y < 0.0031308f ? srLo.y : srHi.y, linO.z < 0.0031308f ? srLo.z : srHi.z);\n"
           << "            }\n";
    } else if (pl.colorSpace == 3) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 pqY  = exp2(log2(max(saturate(linO * (300.0f / 10000.0f)), 1e-7f)) * 0.1593017578125f);\n"
           << "                outC = max(exp2(log2(max((0.8359375f + 18.8515625f * pqY) / (1.0f + 18.6875f * pqY), 1e-7f)) * 78.84375f), 0.0f);\n"
           << "            }\n";
    }
    os << R"HLSL(            rw_mlsr_output_color[uint2(ox, oy)] = min(max(outC, 0.0f), 64000.0f);
        }
    } else {
        [unroll] for (uint sp = 0u; sp < 4u; ++sp) {
            uint ox = (hx << 1) | (sp & 1u), oy = (hy << 1) | (sp >> 1);
            rw_recurrent_0[uint2(ox, oy)] = half4(1.0f / (exp2(spRec[sp]) + 1.0f));
            float4 kp = spKer[sp];
            float e2  = exp2(kp.x);
            float rho = (e2 - 1.0f) / (e2 + 1.0f);
            float gx  = 2.0f / (exp2(kp.y) + 1.0f);
            float gy  = 2.0f / (exp2(kp.z) + 1.0f);
            float gx2 = (gx * gx) * K_GAUSS, gy2 = (gy * gy) * K_GAUSS;
            float cxy = ((rho * 2.0f) * gx * gy) * K_GAUSS;

            float cx = (float(ox) + 0.5f) * inv_scale.x + (jitter.x - 0.5f);
            float cy = (float(oy) + 0.5f) * inv_scale.y + (jitter.y - 0.5f);
            int ix = int(round(cx)), iy = int(round(cy));
            float3 sumC = float3(0.0f, 0.0f, 0.0f);
            float  sumW = 0.0f;
            [loop] for (int ky = -1; ky <= 1; ++ky) {
                int sy = clamp(iy + ky, 0, maxLrY);
                float fy = (float(uint(iy + ky)) - cy) * scale.y;
                float fy_cxy = fy * cxy, fy2_g = (fy * fy) * gy2;
                [unroll] for (int kx = -1; kx <= 1; ++kx) {
                    int sx = clamp(ix + kx, 0, maxLrX);
                    float fx = (float(uint(ix + kx)) - cx) * scale.x;
                    float w = exp2((fy_cxy + fx * gx2) * fx + fy2_g);
                    float3 rawC = r_input_color.Load(int3(sx, sy, 0));
)HLSL";
    if (pl.colorSpace == 1) {
        os << "                    float3 tc = rawC;\n";
    } else if (pl.colorSpace == 2) {
        os << "                    float3 linHi = exp2(log2(max((rawC + 0.055f) * (1.0f / 1.055f), 1e-7f)) * 2.4f);\n"
           << "                    float3 linLo = rawC * (1.0f / 12.92f);\n"
           << "                    float3 linC  = float3(rawC.x < 0.04045f ? linLo.x : linHi.x, rawC.y < 0.04045f ? linLo.y : linHi.y, rawC.z < 0.04045f ? linLo.z : linHi.z);\n"
           << "                    float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else if (pl.colorSpace == 3) {
        os << "                    float3 pqP  = exp2(log2(max(saturate(rawC), 1e-7f)) * (1.0f / 78.84375f));\n"
           << "                    float3 linC = max(exp2(log2(max(max(pqP - 0.8359375f, 0.0f) / max(18.8515625f - 18.6875f * pqP, 1e-7f), 1e-7f)) * (1.0f / 0.1593017578125f)) * (10000.0f / 300.0f), 0.0f);\n"
           << "                    float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else {
        os << "                    float3 tc = max(log2(rawC * exp150 + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    }
    os << R"HLSL(                    sumC += tc * w; sumW += w;
                }
            }
            float3 upC = sumC * (1.0f / sumW);
            float alpha = 1.0f / (exp2(kp.w) + 1.0f);
            float3 repC = float3(r_reprojected_color.Load(int3(ox, oy, 0)));
            float3 histC = repC * alpha + (1.0f - alpha) * upC;
            rw_history_color[uint2(ox, oy)] = histC;
            float3 outC = histC;
)HLSL";
    if (pl.colorSpace == 0) {
        os << "            if (rcas_enabled == 0u) outC = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n";
    } else if (pl.colorSpace == 2) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 srHi = 1.055f * exp2(log2(max(linO, 1e-7f)) * (1.0f / 2.4f)) - 0.055f;\n"
           << "                float3 srLo = linO * 12.92f;\n"
           << "                outC = float3(linO.x < 0.0031308f ? srLo.x : srHi.x, linO.y < 0.0031308f ? srLo.y : srHi.y, linO.z < 0.0031308f ? srLo.z : srHi.z);\n"
           << "            }\n";
    } else if (pl.colorSpace == 3) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 pqY  = exp2(log2(max(saturate(linO * (300.0f / 10000.0f)), 1e-7f)) * 0.1593017578125f);\n"
           << "                outC = max(exp2(log2(max((0.8359375f + 18.8515625f * pqY) / (1.0f + 18.6875f * pqY), 1e-7f)) * 78.84375f), 0.0f);\n"
           << "            }\n";
    }
    os << R"HLSL(            rw_mlsr_output_color[uint2(ox, oy)] = min(max(outC, 0.0f), 64000.0f);
        }
    }
}
)HLSL";
    return writeTextFile(outPath, os.str());
}


// ============================================================================
// 13B. POSTPASS RDNA 2 (Wave64 Zero-Alloca DP4A + 9 KB Dual-Reuse LDS + Folded exp2, ZERO WMMA!)
// ============================================================================
static inline bool generatePostpassRDNA2HLSL(const NoExcuseModel& nm, const PassLayout& pl, const std::string& outPath, uint32_t inBaseOverride = 0u) {
    std::vector<uint32_t> w1Flat(144 * 4), w2Flat(32 * 4), w3Flat(32 * 4), w4Flat(32 * 4);
    for (int t = 0; t < 9; ++t)
        for (int oc = 0; oc < 16; ++oc)
            pack16_s8(&nm.pp.w1.wq[(t * 16 + oc) * 16], &w1Flat[(t * 16 + oc) * 4]);
    for (int oc = 0; oc < 32; ++oc)
        pack16_s8(&nm.pp.w2.wq[oc * 16], &w2Flat[oc * 4]);
    for (int oc = 0; oc < 16; ++oc)
        for (int ip = 0; ip < 2; ++ip)
            pack16_s8(&nm.pp.w3.wq[oc * 32 + ip * 16], &w3Flat[(oc * 2 + ip) * 4]);
    for (int oc = 0; oc < 32; ++oc)
        pack16_s8(&nm.pp_w4.wq[oc * 16], &w4Flat[oc * 4]);

    std::vector<float> k4Rec(16), d4Rec(16), k4Ker(16), d4Ker(16);
    for (int sp = 0; sp < 4; ++sp) {
        for (int i = 0; i < 4; ++i) {
            k4Rec[sp*4 + i] = nm.pp_w4.k[sp*8 + i];
            d4Rec[sp*4 + i] = nm.pp_w4.d[sp*8 + i];
            k4Ker[sp*4 + i] = nm.pp_w4.k[sp*8 + 4 + i];
            d4Ker[sp*4 + i] = nm.pp_w4.d[sp*8 + 4 + i];
        }
    }

    std::ostringstream os;
    os << "// NoExcuse-SR RDNA 2 Wave64 Zero-Alloca DP4A + 9 KB LDS postpass (rowStride=" << pl.rowStride << ")\n";
    os << R"HLSL(cbuffer MLSR_Optimized_Constants : register(b1) {
    float2 inv_size;
    float2 scale;
    float2 inv_scale;
    float2 jitter;
    float2 mv_scale;
    float2 tex_size;
    float2 max_renderSize;
    float2 fMotionVectorJitterCancellation;
    uint   width;
    uint   height;
    uint   reset;
    uint   width_lr;
    uint   height_lr;
    float  preExposure;
    float  previous_preExposure;
    uint   rcas_enabled;
    float  rcas_sharpness;
    float  pad;
};

Texture2D<float3>   r_input_color           : register(t3);
Texture2D<half3>    r_reprojected_color     : register(t9);
)HLSL";
    if (pl.useInputExposure) {
        os << "Texture2D<float>    r_input_exposure        : register(t6);\n";
        os << "RWTexture2D<float>  rw_auto_exposure_texture: register(u9);\n";
    } else if (pl.colorSpace == 0) {
        os << "Texture2D<float>    r_auto_exposure_texture : register(t17);\n";
    }
    os << R"HLSL(RWByteAddressBuffer ScratchBuffer           : register(u13);
RWTexture2D<float3> rw_history_color        : register(u1);
RWTexture2D<float3> rw_mlsr_output_color    : register(u2);
RWTexture2D<half4>  rw_recurrent_0          : register(u6);

groupshared uint sMem[2304];

)HLSL";
    emitConstU4Array(os, "W1", w1Flat);
    emitConstU4Array(os, "W2", w2Flat);
    emitConstU4Array(os, "W3", w3Flat);
    emitConstU4Array(os, "W4", w4Flat);
    emitConstF4Array(os, "K1", nm.pp.w1.k); emitConstF4Array(os, "D1", nm.pp.w1.d);
    emitConstF4Array(os, "K2", nm.pp.w2.k); emitConstF4Array(os, "D2", nm.pp.w2.d);
    emitConstF4Array(os, "K3", nm.pp.w3.k); emitConstF4Array(os, "D3", nm.pp.w3.d); emitConstF4Array(os, "KS3", nm.pp.w3.ks);
    emitConstF4Array(os, "K4_REC", k4Rec); emitConstF4Array(os, "D4_REC", d4Rec);
    emitConstF4Array(os, "K4_KER", k4Ker); emitConstF4Array(os, "D4_KER", d4Ker);

    os << R"HLSL(
int Dot16(uint4 v, uint4 w, int acc) {
    acc = dot4add_i8packed(v.x, w.x, acc);
    acc = dot4add_i8packed(v.y, w.y, acc);
    acc = dot4add_i8packed(v.z, w.z, acc);
    acc = dot4add_i8packed(v.w, w.w, acc);
    return acc;
}
uint PackF4(int4 a, float4 k, float4 d) {
    return uint(pack_clamp_s8(int4(round(float4(a) * k + d))));
}
uint PackResF4(uint skipPk, int4 a, float4 k, float4 d, float4 ks) {
    int4 s = unpack_s8s32(int8_t4_packed(skipPk));
    return uint(pack_clamp_s8(int4(round(float4(a) * k + float4(s) * ks + d))));
}
void AccTap16(uint4 v, uint wb, inout int4 a0, inout int4 a1, inout int4 a2, inout int4 a3) {
    a0.x = Dot16(v, W1[wb+0u],  a0.x); a0.y = Dot16(v, W1[wb+1u],  a0.y); a0.z = Dot16(v, W1[wb+2u],  a0.z); a0.w = Dot16(v, W1[wb+3u],  a0.w);
    a1.x = Dot16(v, W1[wb+4u],  a1.x); a1.y = Dot16(v, W1[wb+5u],  a1.y); a1.z = Dot16(v, W1[wb+6u],  a1.z); a1.w = Dot16(v, W1[wb+7u],  a1.w);
    a2.x = Dot16(v, W1[wb+8u],  a2.x); a2.y = Dot16(v, W1[wb+9u],  a2.y); a2.z = Dot16(v, W1[wb+10u], a2.z); a2.w = Dot16(v, W1[wb+11u], a2.w);
    a3.x = Dot16(v, W1[wb+12u], a3.x); a3.y = Dot16(v, W1[wb+13u], a3.y); a3.z = Dot16(v, W1[wb+14u], a3.z); a3.w = Dot16(v, W1[wb+15u], a3.w);
}
uint Conv16to4W2(uint4 v, uint wb, uint kb) {
    int4 a = int4(Dot16(v, W2[wb+0u], 0), Dot16(v, W2[wb+1u], 0), Dot16(v, W2[wb+2u], 0), Dot16(v, W2[wb+3u], 0));
    return PackF4(a, K2[kb], D2[kb]);
}
uint Conv32to4W3(uint4 h0, uint4 h1, uint wb, uint kb, uint sk) {
    int4 a = int4(
        Dot16(h1, W3[wb+1u], Dot16(h0, W3[wb+0u], 0)),
        Dot16(h1, W3[wb+3u], Dot16(h0, W3[wb+2u], 0)),
        Dot16(h1, W3[wb+5u], Dot16(h0, W3[wb+4u], 0)),
        Dot16(h1, W3[wb+7u], Dot16(h0, W3[wb+6u], 0)));
    return PackResF4(sk, a, K3[kb], D3[kb], KS3[kb]);
}
float4 Conv16to4W4(uint4 s3, uint wb, float4 k, float4 d) {
    int4 a = int4(Dot16(s3, W4[wb+0u], 0), Dot16(s3, W4[wb+1u], 0), Dot16(s3, W4[wb+2u], 0), Dot16(s3, W4[wb+3u], 0));
    return float4(a) * k + d;
}
void LoadScratchElem(uint idx, uint gx16, uint gy16, int halfW, int halfH) {
    uint ty = idx / 18u;
    uint tx = idx - ty * 18u;
    int sx = int(gx16) + int(tx) - 1;
    int sy = int(gy16) + int(ty) - 1;
    uint4 v = uint4(0u, 0u, 0u, 0u);
    if (sx >= 0 && sx < halfW && sy >= 0 && sy < halfH) {
        v = ScratchBuffer.Load4()HLSL" << inBaseOverride << R"HLSL(u + uint(sy + 1) * )HLSL" << pl.rowStride << R"HLSL(u + uint(sx + 1) * 16u);
    }
    uint b = idx * 4u;
    sMem[b + 0u] = v.x; sMem[b + 1u] = v.y; sMem[b + 2u] = v.z; sMem[b + 3u] = v.w;
}

[WaveSize(64)]
[numthreads(256, 1, 1)]
void fsr4_model_v07_fp8_no_scale_postpass(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {
)HLSL";
    if (pl.useInputExposure) {
        os << "    if ((gid.x | gid.y | gtid) == 0u) {\n"
           << "        float rawE0 = r_input_exposure.Load(int3(0, 0, 0));\n"
           << "        rw_auto_exposure_texture[uint2(1, 0)] = (rawE0 == 0.0f) ? 1.0f : rawE0;\n"
           << "    }\n";
    }
    os << R"HLSL(    const uint halfW = uint(int(width) / 2);
    const uint halfH = uint(int(height) / 2);
    const uint lx = gtid & 15u, ly = gtid >> 4;
    const uint hx = gid.x * 16u + lx, hy = gid.y * 16u + ly;

    LoadScratchElem(gtid, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));
    if (gtid < 68u) LoadScratchElem(gtid + 256u, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));
    GroupMemoryBarrierWithGroupSync();

    int4 a0 = int4(0,0,0,0), a1 = int4(0,0,0,0), a2 = int4(0,0,0,0), a3 = int4(0,0,0,0);
    uint4 skip0 = uint4(0,0,0,0);
    [unroll] for (uint dy = 0u; dy < 3u; ++dy) {
        [unroll] for (uint dx = 0u; dx < 3u; ++dx) {
            uint li = ((ly + dy) * 18u + (lx + dx)) * 4u;
            uint4 v = uint4(sMem[li], sMem[li+1u], sMem[li+2u], sMem[li+3u]);
            if (dy == 1u && dx == 1u) skip0 = v;
            AccTap16(v, (dy * 3u + dx) * 16u, a0, a1, a2, a3);
        }
    }
    const uint4 s1 = uint4(PackF4(a0, K1[0], D1[0]), PackF4(a1, K1[1], D1[1]), PackF4(a2, K1[2], D1[2]), PackF4(a3, K1[3], D1[3]));
    const uint4 h0 = uint4(Conv16to4W2(s1, 0u, 0u),  Conv16to4W2(s1, 4u, 1u),  Conv16to4W2(s1, 8u, 2u),  Conv16to4W2(s1, 12u, 3u));
    const uint4 h1 = uint4(Conv16to4W2(s1, 16u, 4u), Conv16to4W2(s1, 20u, 5u), Conv16to4W2(s1, 24u, 6u), Conv16to4W2(s1, 28u, 7u));
    const uint4 s3 = uint4(
        Conv32to4W3(h0, h1, 0u,  0u, skip0.x),
        Conv32to4W3(h0, h1, 8u,  1u, skip0.y),
        Conv32to4W3(h0, h1, 16u, 2u, skip0.z),
        Conv32to4W3(h0, h1, 24u, 3u, skip0.w));

    float4 spRec[4], spKer[4];
    spRec[0] = Conv16to4W4(s3,  0u, K4_REC[0], D4_REC[0]);
    spKer[0] = Conv16to4W4(s3,  4u, K4_KER[0], D4_KER[0]);
    spRec[1] = Conv16to4W4(s3,  8u, K4_REC[1], D4_REC[1]);
    spKer[1] = Conv16to4W4(s3, 12u, K4_KER[1], D4_KER[1]);
    spRec[2] = Conv16to4W4(s3, 16u, K4_REC[2], D4_REC[2]);
    spKer[2] = Conv16to4W4(s3, 20u, K4_KER[2], D4_KER[2]);
    spRec[3] = Conv16to4W4(s3, 24u, K4_REC[3], D4_REC[3]);
    spKer[3] = Conv16to4W4(s3, 28u, K4_KER[3], D4_KER[3]);

)HLSL";
    if (pl.colorSpace == 0) {
        if (pl.useInputExposure) {
            os << "    float rawExp    = r_input_exposure.Load(int3(0, 0, 0));\n"
               << "    float expGain   = ((rawExp == 0.0f) ? 1.0f : rawExp) / preExposure;\n"
               << "    float exp150    = expGain * 150.0f;\n"
               << "    float invExp150 = asfloat(0x3BDA740Eu) / expGain;\n";
        } else {
            os << "    float expGain   = r_auto_exposure_texture.Load(int3(0, 0, 0)) / preExposure;\n"
               << "    float exp150    = expGain * 150.0f;\n"
               << "    float invExp150 = asfloat(0x3BDA740Eu) / expGain;\n";
        }
    } else if (pl.colorSpace == 2 || pl.colorSpace == 3) {
        os << "    float invExp150 = asfloat(0x3BDA740Eu);\n";
    }
    os << R"HLSL(    const float K_LOG_SCALE = asfloat(0x3DA6A830u);
    const float K_GAUSS     = asfloat(0xC050FDD8u);
    const float K_INV_LOG   = asfloat(0x41449E88u);

    int ox0 = int(gid.x * 32u), oy0 = int(gid.y * 32u);
    int lrMinX = int(round((float(ox0) + 0.5f) * inv_scale.x + (jitter.x - 0.5f))) - 1;
    int lrMinY = int(round((float(oy0) + 0.5f) * inv_scale.y + (jitter.y - 0.5f))) - 1;
    int lrMaxX = int(round((float(ox0 + 31) + 0.5f) * inv_scale.x + (jitter.x - 0.5f))) + 1;
    int lrMaxY = int(round((float(oy0 + 31) + 0.5f) * inv_scale.y + (jitter.y - 0.5f))) + 1;
    int lrW = lrMaxX - lrMinX + 1, lrH = lrMaxY - lrMinY + 1, totLr = lrW * lrH;
    bool useColorLds = (lrW > 0 && lrH > 0 && totLr <= 768);

    GroupMemoryBarrierWithGroupSync();
    if (useColorLds) {
        int maxLrX = int(width_lr) - 1, maxLrY = int(height_lr) - 1;
        for (int idx = int(gtid); idx < totLr; idx += 256) {
            int cy = idx / lrW, cx = idx - cy * lrW;
            int sx = clamp(lrMinX + cx, 0, maxLrX), sy = clamp(lrMinY + cy, 0, maxLrY);
            float3 rawC = r_input_color.Load(int3(sx, sy, 0));
)HLSL";
    if (pl.colorSpace == 1) {
        os << "            float3 tc = rawC;\n";
    } else if (pl.colorSpace == 2) {
        os << "            float3 linHi = exp2(log2(max((rawC + 0.055f) * (1.0f / 1.055f), 1e-7f)) * 2.4f);\n"
           << "            float3 linLo = rawC * (1.0f / 12.92f);\n"
           << "            float3 linC  = float3(rawC.x < 0.04045f ? linLo.x : linHi.x, rawC.y < 0.04045f ? linLo.y : linHi.y, rawC.z < 0.04045f ? linLo.z : linHi.z);\n"
           << "            float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else if (pl.colorSpace == 3) {
        os << "            float3 pqP  = exp2(log2(max(saturate(rawC), 1e-7f)) * (1.0f / 78.84375f));\n"
           << "            float3 linC = max(exp2(log2(max(max(pqP - 0.8359375f, 0.0f) / max(18.8515625f - 18.6875f * pqP, 1e-7f), 1e-7f)) * (1.0f / 0.1593017578125f)) * (10000.0f / 300.0f), 0.0f);\n"
           << "            float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else {
        os << "            float3 tc = max(log2(rawC * exp150 + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    }
    os << R"HLSL(            int b = idx * 3;
            sMem[b + 0] = asuint(tc.x); sMem[b + 1] = asuint(tc.y); sMem[b + 2] = asuint(tc.z);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (hx >= halfW || hy >= halfH) return;
    int maxLrX = int(width_lr) - 1, maxLrY = int(height_lr) - 1;

    if (useColorLds) {
        [unroll] for (uint sp = 0u; sp < 4u; ++sp) {
            uint ox = (hx << 1) | (sp & 1u), oy = (hy << 1) | (sp >> 1);
            rw_recurrent_0[uint2(ox, oy)] = half4(1.0f / (exp2(spRec[sp]) + 1.0f));

            float4 kp = spKer[sp];
            float e2  = exp2(kp.x);
            float rho = (e2 - 1.0f) / (e2 + 1.0f);
            float gx  = 2.0f / (exp2(kp.y) + 1.0f);
            float gy  = 2.0f / (exp2(kp.z) + 1.0f);
            float gx2 = (gx * gx) * K_GAUSS, gy2 = (gy * gy) * K_GAUSS;
            float cxy = ((rho * 2.0f) * gx * gy) * K_GAUSS;

            float cx = (float(ox) + 0.5f) * inv_scale.x + (jitter.x - 0.5f);
            float cy = (float(oy) + 0.5f) * inv_scale.y + (jitter.y - 0.5f);
            int ix = int(round(cx)), iy = int(round(cy));
            float fx0 = (float(uint(ix - 1)) - cx) * scale.x;
            float fx1 = (float(uint(ix    )) - cx) * scale.x;
            float fx2 = (float(uint(ix + 1)) - cx) * scale.x;
            float fx0_g = fx0 * gx2, fx1_g = fx1 * gx2, fx2_g = fx2 * gx2;

            float3 sumC = float3(0.0f, 0.0f, 0.0f);
            float  sumW = 0.0f;
            int rowBase = (iy - 1 - lrMinY) * lrW + (ix - 1 - lrMinX);
            [unroll] for (int ky = -1; ky <= 1; ++ky) {
                float fy = (float(uint(iy + ky)) - cy) * scale.y;
                float fy_cxy = fy * cxy, fy2_g = (fy * fy) * gy2;
                int li = rowBase * 3;
                float w0 = exp2((fy_cxy + fx0_g) * fx0 + fy2_g);
                float3 c0 = float3(asfloat(sMem[li]), asfloat(sMem[li+1]), asfloat(sMem[li+2]));
                float w1 = exp2((fy_cxy + fx1_g) * fx1 + fy2_g);
                float3 c1 = float3(asfloat(sMem[li+3]), asfloat(sMem[li+4]), asfloat(sMem[li+5]));
                float w2 = exp2((fy_cxy + fx2_g) * fx2 + fy2_g);
                float3 c2 = float3(asfloat(sMem[li+6]), asfloat(sMem[li+7]), asfloat(sMem[li+8]));
                sumC += c0 * w0 + c1 * w1 + c2 * w2;
                sumW += w0 + w1 + w2;
                rowBase += lrW;
            }
            float3 upC = sumC * (1.0f / sumW);
            float alpha = 1.0f / (exp2(kp.w) + 1.0f);
            float3 repC = float3(r_reprojected_color.Load(int3(ox, oy, 0)));
            float3 histC = repC * alpha + (1.0f - alpha) * upC;
            rw_history_color[uint2(ox, oy)] = histC;
            float3 outC = histC;
)HLSL";
    if (pl.colorSpace == 0) {
        os << "            if (rcas_enabled == 0u) outC = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n";
    } else if (pl.colorSpace == 2) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 srHi = 1.055f * exp2(log2(max(linO, 1e-7f)) * (1.0f / 2.4f)) - 0.055f;\n"
           << "                float3 srLo = linO * 12.92f;\n"
           << "                outC = float3(linO.x < 0.0031308f ? srLo.x : srHi.x, linO.y < 0.0031308f ? srLo.y : srHi.y, linO.z < 0.0031308f ? srLo.z : srHi.z);\n"
           << "            }\n";
    } else if (pl.colorSpace == 3) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 pqY  = exp2(log2(max(saturate(linO * (300.0f / 10000.0f)), 1e-7f)) * 0.1593017578125f);\n"
           << "                outC = max(exp2(log2(max((0.8359375f + 18.8515625f * pqY) / (1.0f + 18.6875f * pqY), 1e-7f)) * 78.84375f), 0.0f);\n"
           << "            }\n";
    }
    os << R"HLSL(            rw_mlsr_output_color[uint2(ox, oy)] = min(max(outC, 0.0f), 64000.0f);
        }
    } else {
        [unroll] for (uint sp = 0u; sp < 4u; ++sp) {
            uint ox = (hx << 1) | (sp & 1u), oy = (hy << 1) | (sp >> 1);
            rw_recurrent_0[uint2(ox, oy)] = half4(1.0f / (exp2(spRec[sp]) + 1.0f));
            float4 kp = spKer[sp];
            float e2  = exp2(kp.x);
            float rho = (e2 - 1.0f) / (e2 + 1.0f);
            float gx  = 2.0f / (exp2(kp.y) + 1.0f);
            float gy  = 2.0f / (exp2(kp.z) + 1.0f);
            float gx2 = (gx * gx) * K_GAUSS, gy2 = (gy * gy) * K_GAUSS;
            float cxy = ((rho * 2.0f) * gx * gy) * K_GAUSS;

            float cx = (float(ox) + 0.5f) * inv_scale.x + (jitter.x - 0.5f);
            float cy = (float(oy) + 0.5f) * inv_scale.y + (jitter.y - 0.5f);
            int ix = int(round(cx)), iy = int(round(cy));
            float3 sumC = float3(0.0f, 0.0f, 0.0f);
            float  sumW = 0.0f;
            [loop] for (int ky = -1; ky <= 1; ++ky) {
                int sy = clamp(iy + ky, 0, maxLrY);
                float fy = (float(uint(iy + ky)) - cy) * scale.y;
                float fy_cxy = fy * cxy, fy2_g = (fy * fy) * gy2;
                [unroll] for (int kx = -1; kx <= 1; ++kx) {
                    int sx = clamp(ix + kx, 0, maxLrX);
                    float fx = (float(uint(ix + kx)) - cx) * scale.x;
                    float w = exp2((fy_cxy + fx * gx2) * fx + fy2_g);
                    float3 rawC = r_input_color.Load(int3(sx, sy, 0));
)HLSL";
    if (pl.colorSpace == 1) {
        os << "                    float3 tc = rawC;\n";
    } else if (pl.colorSpace == 2) {
        os << "                    float3 linHi = exp2(log2(max((rawC + 0.055f) * (1.0f / 1.055f), 1e-7f)) * 2.4f);\n"
           << "                    float3 linLo = rawC * (1.0f / 12.92f);\n"
           << "                    float3 linC  = float3(rawC.x < 0.04045f ? linLo.x : linHi.x, rawC.y < 0.04045f ? linLo.y : linHi.y, rawC.z < 0.04045f ? linLo.z : linHi.z);\n"
           << "                    float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else if (pl.colorSpace == 3) {
        os << "                    float3 pqP  = exp2(log2(max(saturate(rawC), 1e-7f)) * (1.0f / 78.84375f));\n"
           << "                    float3 linC = max(exp2(log2(max(max(pqP - 0.8359375f, 0.0f) / max(18.8515625f - 18.6875f * pqP, 1e-7f), 1e-7f)) * (1.0f / 0.1593017578125f)) * (10000.0f / 300.0f), 0.0f);\n"
           << "                    float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else {
        os << "                    float3 tc = max(log2(rawC * exp150 + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    }
    os << R"HLSL(                    sumC += tc * w; sumW += w;
                }
            }
            float3 upC = sumC * (1.0f / sumW);
            float alpha = 1.0f / (exp2(kp.w) + 1.0f);
            float3 repC = float3(r_reprojected_color.Load(int3(ox, oy, 0)));
            float3 histC = repC * alpha + (1.0f - alpha) * upC;
            rw_history_color[uint2(ox, oy)] = histC;
            float3 outC = histC;
)HLSL";
    if (pl.colorSpace == 0) {
        os << "            if (rcas_enabled == 0u) outC = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n";
    } else if (pl.colorSpace == 2) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 srHi = 1.055f * exp2(log2(max(linO, 1e-7f)) * (1.0f / 2.4f)) - 0.055f;\n"
           << "                float3 srLo = linO * 12.92f;\n"
           << "                outC = float3(linO.x < 0.0031308f ? srLo.x : srHi.x, linO.y < 0.0031308f ? srLo.y : srHi.y, linO.z < 0.0031308f ? srLo.z : srHi.z);\n"
           << "            }\n";
    } else if (pl.colorSpace == 3) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 pqY  = exp2(log2(max(saturate(linO * (300.0f / 10000.0f)), 1e-7f)) * 0.1593017578125f);\n"
           << "                outC = max(exp2(log2(max((0.8359375f + 18.8515625f * pqY) / (1.0f + 18.6875f * pqY), 1e-7f)) * 78.84375f), 0.0f);\n"
           << "            }\n";
    }
    os << R"HLSL(            rw_mlsr_output_color[uint2(ox, oy)] = min(max(outC, 0.0f), 64000.0f);
        }
    }
}
)HLSL";
    return writeTextFile(outPath, os.str());
}


// ============================================================================
// 14. HYBRID INTERNAL-FP16 PASS 1, 2, 12 (Wave64 Direct-Load dot2add, Scratch=INT8, 0 WMMA, 0 alloca)
// ============================================================================
static inline bool generatePass16FP16HLSL(const FP16Block& fb, const PassLayout& pl, const std::string& outPath) {
    // Safe exact power-of-2 exponent boost for W1*inS so FP16 never underflows to subnormals!
    float maxW1 = 1e-7f;
    for (int t = 0; t < 9; ++t)
        for (int oc = 0; oc < 16; ++oc)
            for (int ic = 0; ic < 16; ++ic) {
                float v = fabsf(fb.raw.w1.w[(t * 16 + oc) * 16 + ic] * fb.inS[ic]);
                if (v > maxW1) maxW1 = v;
            }
    float G1 = 64.0f;
    while (G1 > 1.0f && maxW1 * G1 > 16384.0f) G1 *= 0.5f;
    float invG1 = 1.0f / G1;

    std::vector<uint32_t> w1Flat(144 * 8), w2Flat(32 * 8), w3Flat(16 * 16);
    for (int t = 0; t < 9; ++t)
        for (int oc = 0; oc < 16; ++oc) {
            float tmp[16];
            for (int ic = 0; ic < 16; ++ic) tmp[ic] = fb.raw.w1.w[(t * 16 + oc) * 16 + ic] * fb.inS[ic] * G1;
            pack16_f16_u32(tmp, &w1Flat[(t * 16 + oc) * 8]);
        }
    for (int oc = 0; oc < 32; ++oc)
        pack16_f16_u32(&fb.raw.w2.w[oc * 16], &w2Flat[oc * 8]);
    for (int oc = 0; oc < 16; ++oc) {
        pack16_f16_u32(&fb.raw.w3.w[oc * 32 + 0],  &w3Flat[oc * 16 + 0]);
        pack16_f16_u32(&fb.raw.w3.w[oc * 32 + 16], &w3Flat[oc * 16 + 8]);
    }
    std::vector<float> b1Boost(16), invOut(16), ks(16), b3Out(16);
    for (int c = 0; c < 16; ++c) {
        b1Boost[c] = fb.raw.w1.b[c] * G1;
        invOut[c]  = 1.0f / fb.outS[c];
        ks[c]      = fb.inS[c] * invOut[c];
        b3Out[c]   = fb.raw.w3.b[c] * invOut[c];
    }

    std::ostringstream os;
    os << "// NoExcuse-SR v2.0 Hybrid Internal-FP16 Wave64 dot2add 16ch ResBlock (Scratch=INT8): " << pl.entryName << "\n";
    os << "cbuffer CsTensorSizes : register(b0) { uint4 tensorSizes[17]; };\n";
    os << "RWByteAddressBuffer ScratchBuffer : register(u13);\n\n";
    emitConstU4Array(os, "W1", w1Flat);
    emitConstU4Array(os, "W2", w2Flat);
    emitConstU4Array(os, "W3", w3Flat);
    emitConstF4Array(os, "B1",  b1Boost);
    emitConstF4Array(os, "B2",  fb.raw.w2.b);
    emitConstF4Array(os, "IO3", invOut);
    emitConstF4Array(os, "KS3", ks);
    emitConstF4Array(os, "B3",  b3Out);

    os << R"HLSL(
half2 UH2(uint u) {
    return half2(asfloat16(uint16_t(u & 0xFFFFu)), asfloat16(uint16_t(u >> 16u)));
}
float Dot16F(half2 x0, half2 x1, half2 x2, half2 x3, half2 x4, half2 x5, half2 x6, half2 x7, uint4 w0, uint4 w1, float acc) {
    acc = dot2add(x0, UH2(w0.x), acc); acc = dot2add(x1, UH2(w0.y), acc);
    acc = dot2add(x2, UH2(w0.z), acc); acc = dot2add(x3, UH2(w0.w), acc);
    acc = dot2add(x4, UH2(w1.x), acc); acc = dot2add(x5, UH2(w1.y), acc);
    acc = dot2add(x6, UH2(w1.z), acc); acc = dot2add(x7, UH2(w1.w), acc);
    return acc;
}
void UnpackI8ToH2(uint4 v, out half2 x0, out half2 x1, out half2 x2, out half2 x3, out half2 x4, out half2 x5, out half2 x6, out half2 x7) {
    int4 i0 = unpack_s8s32(int8_t4_packed(v.x)); x0 = half2(i0.xy); x1 = half2(i0.zw);
    int4 i1 = unpack_s8s32(int8_t4_packed(v.y)); x2 = half2(i1.xy); x3 = half2(i1.zw);
    int4 i2 = unpack_s8s32(int8_t4_packed(v.z)); x4 = half2(i2.xy); x5 = half2(i2.zw);
    int4 i3 = unpack_s8s32(int8_t4_packed(v.w)); x6 = half2(i3.xy); x7 = half2(i3.zw);
}
void AccTap16F(uint4 v, uint wb, inout float4 a0, inout float4 a1, inout float4 a2, inout float4 a3) {
    half2 x0, x1, x2, x3, x4, x5, x6, x7;
    UnpackI8ToH2(v, x0, x1, x2, x3, x4, x5, x6, x7);
    a0.x = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+0u],  W1[wb+1u],  a0.x);
    a0.y = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+2u],  W1[wb+3u],  a0.y);
    a0.z = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+4u],  W1[wb+5u],  a0.z);
    a0.w = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+6u],  W1[wb+7u],  a0.w);
    a1.x = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+8u],  W1[wb+9u],  a1.x);
    a1.y = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+10u], W1[wb+11u], a1.y);
    a1.z = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+12u], W1[wb+13u], a1.z);
    a1.w = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+14u], W1[wb+15u], a1.w);
    a2.x = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+16u], W1[wb+17u], a2.x);
    a2.y = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+18u], W1[wb+19u], a2.y);
    a2.z = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+20u], W1[wb+21u], a2.z);
    a2.w = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+22u], W1[wb+23u], a2.w);
    a3.x = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+24u], W1[wb+25u], a3.x);
    a3.y = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+26u], W1[wb+27u], a3.y);
    a3.z = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+28u], W1[wb+29u], a3.z);
    a3.w = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+30u], W1[wb+31u], a3.w);
}
half2 Conv16to2ReLU(half2 x0, half2 x1, half2 x2, half2 x3, half2 x4, half2 x5, half2 x6, half2 x7, uint wb, float2 b) {
    float r0 = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W2[wb+0u], W2[wb+1u], b.x);
    float r1 = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W2[wb+2u], W2[wb+3u], b.y);
    return half2(max(r0, 0.0f), max(r1, 0.0f));
}
void Acc16W3F(half2 h0,half2 h1,half2 h2,half2 h3,half2 h4,half2 h5,half2 h6,half2 h7, uint wOff,
              inout float4 r0, inout float4 r1, inout float4 r2, inout float4 r3) {
    r0.x = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 0u*4u+wOff], W3[ 0u*4u+wOff+1u], r0.x);
    r0.y = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 1u*4u+wOff], W3[ 1u*4u+wOff+1u], r0.y);
    r0.z = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 2u*4u+wOff], W3[ 2u*4u+wOff+1u], r0.z);
    r0.w = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 3u*4u+wOff], W3[ 3u*4u+wOff+1u], r0.w);
    r1.x = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 4u*4u+wOff], W3[ 4u*4u+wOff+1u], r1.x);
    r1.y = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 5u*4u+wOff], W3[ 5u*4u+wOff+1u], r1.y);
    r1.z = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 6u*4u+wOff], W3[ 6u*4u+wOff+1u], r1.z);
    r1.w = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 7u*4u+wOff], W3[ 7u*4u+wOff+1u], r1.w);
    r2.x = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 8u*4u+wOff], W3[ 8u*4u+wOff+1u], r2.x);
    r2.y = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 9u*4u+wOff], W3[ 9u*4u+wOff+1u], r2.y);
    r2.z = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[10u*4u+wOff], W3[10u*4u+wOff+1u], r2.z);
    r2.w = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[11u*4u+wOff], W3[11u*4u+wOff+1u], r2.w);
    r3.x = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[12u*4u+wOff], W3[12u*4u+wOff+1u], r3.x);
    r3.y = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[13u*4u+wOff], W3[13u*4u+wOff+1u], r3.y);
    r3.z = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[14u*4u+wOff], W3[14u*4u+wOff+1u], r3.z);
    r3.w = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[15u*4u+wOff], W3[15u*4u+wOff+1u], r3.w);
}
uint PackResW3F(float4 a, uint kb, uint skipPk) {
    int4 s = unpack_s8s32(int8_t4_packed(skipPk));
    return uint(pack_clamp_s8(int4(round(a * IO3[kb] + float4(s) * KS3[kb] + B3[kb]))));
}

[WaveSize(64)]
[numthreads(64, 1, 1)]
void )HLSL" << pl.entryName << "(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {\n";

    os << "    const uint x = gid.x * 64u + gtid, y = gid.y;\n";
    os << "    if (x > " << pl.maxX << "u || y > " << pl.maxY << "u) return;\n";
    os << "    const uint2 dim = tensorSizes[" << pl.cbIdx << "].xy;\n";
    os << "    if (x >= dim.x || y >= dim.y) return;\n\n";
    os << "    float4 a0 = B1[0], a1 = B1[1], a2 = B1[2], a3 = B1[3];\n";
    os << "    uint4 skip0 = uint4(0,0,0,0);\n";
    os << "    const uint base0 = " << pl.inBase0 << "u + y * " << pl.rowStride << "u + x * 16u;\n";

    for (int dy = 0; dy < 3; ++dy) {
        for (int dx = 0; dx < 3; ++dx) {
            int t = dy * 3 + dx;
            os << "    { uint4 v = ScratchBuffer.Load4(base0 + " << (dy * pl.rowStride + dx * 16u) << "u);\n";
            if (dy == 1 && dx == 1) os << "      skip0 = v;\n";
            os << "      AccTap16F(v, " << (t * 32u) << "u, a0, a1, a2, a3); }\n";
        }
    }
    os << "    const float invG1 = " << fLit(invG1) << ";\n";
    os << "    a0 *= invG1; a1 *= invG1; a2 *= invG1; a3 *= invG1;\n";
    os << R"HLSL(    const half2 s0 = half2(a0.xy), s1 = half2(a0.zw), s2 = half2(a1.xy), s3 = half2(a1.zw);
    const half2 s4 = half2(a2.xy), s5 = half2(a2.zw), s6 = half2(a3.xy), s7 = half2(a3.zw);
    float4 r0 = float4(0,0,0,0), r1 = float4(0,0,0,0), r2 = float4(0,0,0,0), r3 = float4(0,0,0,0);
    {
        half2 h0 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7,  0u, B2[0].xy);
        half2 h1 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7,  4u, B2[0].zw);
        half2 h2 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7,  8u, B2[1].xy);
        half2 h3 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 12u, B2[1].zw);
        half2 h4 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 16u, B2[2].xy);
        half2 h5 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 20u, B2[2].zw);
        half2 h6 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 24u, B2[3].xy);
        half2 h7 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 28u, B2[3].zw);
        Acc16W3F(h0,h1,h2,h3,h4,h5,h6,h7, 0u, r0, r1, r2, r3);
    }
    {
        half2 h0 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 32u, B2[4].xy);
        half2 h1 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 36u, B2[4].zw);
        half2 h2 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 40u, B2[5].xy);
        half2 h3 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 44u, B2[5].zw);
        half2 h4 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 48u, B2[6].xy);
        half2 h5 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 52u, B2[6].zw);
        half2 h6 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 56u, B2[7].xy);
        half2 h7 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 60u, B2[7].zw);
        Acc16W3F(h0,h1,h2,h3,h4,h5,h6,h7, 2u, r0, r1, r2, r3);
    }
    const uint4 outV = uint4(
        PackResW3F(r0, 0u, skip0.x),
        PackResW3F(r1, 1u, skip0.y),
        PackResW3F(r2, 2u, skip0.z),
        PackResW3F(r3, 3u, skip0.w));
)HLSL";
    os << "    ScratchBuffer.Store4(" << pl.outBase0 << "u + (y + 1u) * " << pl.rowStride << "u + (x + 1u) * 16u, outV);\n";
    os << "}\n";
    return writeTextFile(outPath, os.str());
}

// ============================================================================
// 15. HYBRID INTERNAL-FP16 POSTPASS (Wave64 dot2add + 9 KB Dual-Reuse LDS + Folded exp2, 0 WMMA, 0 alloca)
// ============================================================================
static inline bool generatePostpassFP16HLSL(const NoExcuseModel& nm, const PassLayout& pl, const std::string& outPath, uint32_t inBaseOverride = 0u, bool halfWidth = false, bool enableAlphaGuard = false) {
    const auto& fb = nm.pp_f16;
    float maxW1 = 1e-7f;
    for (int t = 0; t < 9; ++t)
        for (int oc = 0; oc < 16; ++oc)
            for (int ic = 0; ic < 16; ++ic) {
                float v = fabsf(fb.raw.w1.w[(t * 16 + oc) * 16 + ic] * fb.inS[ic]);
                if (v > maxW1) maxW1 = v;
            }
    float G1 = 64.0f;
    while (G1 > 1.0f && maxW1 * G1 > 16384.0f) G1 *= 0.5f;
    float invG1 = 1.0f / G1;

    std::vector<uint32_t> w1Flat(144 * 8), w2Flat(32 * 8), w3Flat(16 * 16), w4Flat(32 * 8);
    for (int t = 0; t < 9; ++t)
        for (int oc = 0; oc < 16; ++oc) {
            float tmp[16];
            for (int ic = 0; ic < 16; ++ic) tmp[ic] = fb.raw.w1.w[(t * 16 + oc) * 16 + ic] * fb.inS[ic] * G1;
            pack16_f16_u32(tmp, &w1Flat[(t * 16 + oc) * 8]);
        }
    for (int oc = 0; oc < 32; ++oc)
        pack16_f16_u32(&fb.raw.w2.w[oc * 16], &w2Flat[oc * 8]);
    for (int oc = 0; oc < 16; ++oc) {
        pack16_f16_u32(&fb.raw.w3.w[oc * 32 + 0],  &w3Flat[oc * 16 + 0]);
        pack16_f16_u32(&fb.raw.w3.w[oc * 32 + 16], &w3Flat[oc * 16 + 8]);
    }
    // Pre-fold exp2 logit gains directly into W4 FP16 weights & B4 FP32 biases!
    std::vector<float> b4Rec(16), b4Ker(16);
    for (int sp = 0; sp < 4; ++sp) {
        for (int k = 0; k < 8; ++k) {
            int r = sp * 8 + k;
            float lg = (k == 4) ? +2.8853900817779268f : -1.4426950408889634f;
            float tmp[16];
            for (int ic = 0; ic < 16; ++ic) tmp[ic] = nm.pp_w4_f16.w[r * 16 + ic] * lg;
            pack16_f16_u32(tmp, &w4Flat[r * 8]);
            if (k < 4) b4Rec[sp * 4 + k]       = nm.pp_w4_f16.b[r] * lg;
            else       b4Ker[sp * 4 + (k - 4)] = nm.pp_w4_f16.b[r] * lg;
        }
    }
    std::vector<float> b1Boost(16);
    for (int c = 0; c < 16; ++c) b1Boost[c] = fb.raw.w1.b[c] * G1;

    std::ostringstream os;
    os << "// NoExcuse-SR v2.0 Hybrid Internal-FP16 Wave64 dot2add + 9 KB LDS postpass (rowStride=" << pl.rowStride << ")\n";
    os << R"HLSL(cbuffer MLSR_Optimized_Constants : register(b1) {
    float2 inv_size;
    float2 scale;
    float2 inv_scale;
    float2 jitter;
    float2 mv_scale;
    float2 tex_size;
    float2 max_renderSize;
    float2 fMotionVectorJitterCancellation;
    uint   width;
    uint   height;
    uint   reset;
    uint   width_lr;
    uint   height_lr;
    float  preExposure;
    float  previous_preExposure;
    uint   rcas_enabled;
    float  rcas_sharpness;
    float  pad;
};

Texture2D<float3>   r_input_color           : register(t3);
Texture2D<half3>    r_reprojected_color     : register(t9);
)HLSL";
    if (pl.useInputExposure) {
        os << "Texture2D<float>    r_input_exposure        : register(t6);\n";
        os << "RWTexture2D<float>  rw_auto_exposure_texture: register(u9);\n";
    } else if (pl.colorSpace == 0) {
        os << "Texture2D<float>    r_auto_exposure_texture : register(t17);\n";
    }
    os << R"HLSL(RWByteAddressBuffer ScratchBuffer           : register(u13);
RWTexture2D<float3> rw_history_color        : register(u1);
RWTexture2D<float3> rw_mlsr_output_color    : register(u2);
RWTexture2D<half4>  rw_recurrent_0          : register(u6);

)HLSL";
    if (halfWidth) {
        os << "groupshared uint2 sMem[1656];\n\n";
    } else {
        os << "groupshared uint2 sMem[1168];\n\n";
    }
    emitConstU4Array(os, "W1", w1Flat);
    emitConstU4Array(os, "W2", w2Flat);
    emitConstU4Array(os, "W3", w3Flat);
    emitConstU4Array(os, "W4", w4Flat);
    emitConstF4Array(os, "B1",     b1Boost);
    emitConstF4Array(os, "B2",     fb.raw.w2.b);
    emitConstF4Array(os, "B3",     fb.raw.w3.b);
    emitConstF4Array(os, "IN_S",   fb.inS);
    emitConstF4Array(os, "B4_REC", b4Rec);
    emitConstF4Array(os, "B4_KER", b4Ker);

    os << R"HLSL(
half2 UH2(uint u) {
    return half2(asfloat16(uint16_t(u & 0xFFFFu)), asfloat16(uint16_t(u >> 16u)));
}
uint PH2(half2 h) {
    return uint(asuint16(h.x)) | (uint(asuint16(h.y)) << 16u);
}
float3 UnpackH3(uint2 u) {
    return float3(float(asfloat16(uint16_t(u.x & 0xFFFFu))),
                  float(asfloat16(uint16_t(u.x >> 16u))),
                  float(asfloat16(uint16_t(u.y & 0xFFFFu))));
}
float Dot16F(half2 x0, half2 x1, half2 x2, half2 x3, half2 x4, half2 x5, half2 x6, half2 x7, uint4 w0, uint4 w1, float acc) {
    acc = dot2add(x0, UH2(w0.x), acc); acc = dot2add(x1, UH2(w0.y), acc);
    acc = dot2add(x2, UH2(w0.z), acc); acc = dot2add(x3, UH2(w0.w), acc);
    acc = dot2add(x4, UH2(w1.x), acc); acc = dot2add(x5, UH2(w1.y), acc);
    acc = dot2add(x6, UH2(w1.z), acc); acc = dot2add(x7, UH2(w1.w), acc);
    return acc;
}
void UnpackI8ToH2(uint4 v, out half2 x0, out half2 x1, out half2 x2, out half2 x3, out half2 x4, out half2 x5, out half2 x6, out half2 x7) {
    int4 i0 = unpack_s8s32(int8_t4_packed(v.x)); x0 = half2(i0.xy); x1 = half2(i0.zw);
    int4 i1 = unpack_s8s32(int8_t4_packed(v.y)); x2 = half2(i1.xy); x3 = half2(i1.zw);
    int4 i2 = unpack_s8s32(int8_t4_packed(v.z)); x4 = half2(i2.xy); x5 = half2(i2.zw);
    int4 i3 = unpack_s8s32(int8_t4_packed(v.w)); x6 = half2(i3.xy); x7 = half2(i3.zw);
}
void AccTap16H2(half2 x0, half2 x1, half2 x2, half2 x3, half2 x4, half2 x5, half2 x6, half2 x7, uint wb,
                inout float4 a0, inout float4 a1, inout float4 a2, inout float4 a3) {
    a0.x = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+0u],  W1[wb+1u],  a0.x);
    a0.y = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+2u],  W1[wb+3u],  a0.y);
    a0.z = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+4u],  W1[wb+5u],  a0.z);
    a0.w = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+6u],  W1[wb+7u],  a0.w);
    a1.x = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+8u],  W1[wb+9u],  a1.x);
    a1.y = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+10u], W1[wb+11u], a1.y);
    a1.z = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+12u], W1[wb+13u], a1.z);
    a1.w = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+14u], W1[wb+15u], a1.w);
    a2.x = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+16u], W1[wb+17u], a2.x);
    a2.y = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+18u], W1[wb+19u], a2.y);
    a2.z = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+20u], W1[wb+21u], a2.z);
    a2.w = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+22u], W1[wb+23u], a2.w);
    a3.x = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+24u], W1[wb+25u], a3.x);
    a3.y = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+26u], W1[wb+27u], a3.y);
    a3.z = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+28u], W1[wb+29u], a3.z);
    a3.w = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W1[wb+30u], W1[wb+31u], a3.w);
}
void AccTap16F(uint4 v, uint wb, inout float4 a0, inout float4 a1, inout float4 a2, inout float4 a3) {
    half2 x0, x1, x2, x3, x4, x5, x6, x7;
    UnpackI8ToH2(v, x0, x1, x2, x3, x4, x5, x6, x7);
    AccTap16H2(x0, x1, x2, x3, x4, x5, x6, x7, wb, a0, a1, a2, a3);
}
half2 Conv16to2ReLU(half2 x0, half2 x1, half2 x2, half2 x3, half2 x4, half2 x5, half2 x6, half2 x7, uint wb, float2 b) {
    float r0 = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W2[wb+0u], W2[wb+1u], b.x);
    float r1 = Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W2[wb+2u], W2[wb+3u], b.y);
    return half2(max(r0, 0.0f), max(r1, 0.0f));
}
void Acc16W3Real(half2 h0,half2 h1,half2 h2,half2 h3,half2 h4,half2 h5,half2 h6,half2 h7, uint wOff,
                 inout float4 r0, inout float4 r1, inout float4 r2, inout float4 r3) {
    r0.x = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 0u*4u+wOff], W3[ 0u*4u+wOff+1u], r0.x);
    r0.y = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 1u*4u+wOff], W3[ 1u*4u+wOff+1u], r0.y);
    r0.z = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 2u*4u+wOff], W3[ 2u*4u+wOff+1u], r0.z);
    r0.w = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 3u*4u+wOff], W3[ 3u*4u+wOff+1u], r0.w);
    r1.x = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 4u*4u+wOff], W3[ 4u*4u+wOff+1u], r1.x);
    r1.y = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 5u*4u+wOff], W3[ 5u*4u+wOff+1u], r1.y);
    r1.z = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 6u*4u+wOff], W3[ 6u*4u+wOff+1u], r1.z);
    r1.w = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 7u*4u+wOff], W3[ 7u*4u+wOff+1u], r1.w);
    r2.x = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 8u*4u+wOff], W3[ 8u*4u+wOff+1u], r2.x);
    r2.y = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[ 9u*4u+wOff], W3[ 9u*4u+wOff+1u], r2.y);
    r2.z = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[10u*4u+wOff], W3[10u*4u+wOff+1u], r2.z);
    r2.w = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[11u*4u+wOff], W3[11u*4u+wOff+1u], r2.w);
    r3.x = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[12u*4u+wOff], W3[12u*4u+wOff+1u], r3.x);
    r3.y = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[13u*4u+wOff], W3[13u*4u+wOff+1u], r3.y);
    r3.z = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[14u*4u+wOff], W3[14u*4u+wOff+1u], r3.z);
    r3.w = Dot16F(h0,h1,h2,h3,h4,h5,h6,h7, W3[15u*4u+wOff], W3[15u*4u+wOff+1u], r3.w);
}
float4 Conv16to4W4F(half2 x0, half2 x1, half2 x2, half2 x3, half2 x4, half2 x5, half2 x6, half2 x7, uint wb, float4 b) {
    return float4(
        Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W4[wb+0u], W4[wb+1u], b.x),
        Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W4[wb+2u], W4[wb+3u], b.y),
        Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W4[wb+4u], W4[wb+5u], b.z),
        Dot16F(x0,x1,x2,x3,x4,x5,x6,x7, W4[wb+6u], W4[wb+7u], b.w));
}
)HLSL";
    if (halfWidth) {
        os << "void LoadHwCol(uint idx, uint gx8, uint gy16, int halfW, int halfH) {\n";
        os << "    uint ty = idx / 10u;\n";
        os << "    uint cx = idx - ty * 10u;\n";
        os << "    int sy = int(gy16) + int(ty) - 1;\n";
        os << "    int hwW = (halfW + 1) >> 1;\n";
        os << "    uint4 v = uint4(0u, 0u, 0u, 0u);\n";
        os << "    if (sy >= 0 && sy < halfH && hwW > 0) {\n";
        os << "        int hwX = clamp(int(gx8) + int(cx) - 1, 0, hwW - 1);\n";
        os << "        v = ScratchBuffer.Load4(" << inBaseOverride << "u + uint(sy + 1) * " << pl.rowStride << "u + uint(hwX + 1) * 16u);\n";
        os << "    }\n";
        os << "    uint b = 1296u + idx * 2u;\n";
        os << "    sMem[b + 0u] = v.xy; sMem[b + 1u] = v.zw;\n";
        os << "}\n";
        os << "void ExpandHwHalf(uint idx, uint gx16, uint gy16, int halfW, int halfH) {\n";
        os << "    uint ty = idx / 18u;\n";
        os << "    uint tx = idx - ty * 18u;\n";
        os << "    int sx = int(gx16) + int(tx) - 1;\n";
        os << "    int sy = int(gy16) + int(ty) - 1;\n";
        os << "    uint b = idx * 4u;\n";
        os << "    if (sx >= 0 && sx < halfW && sy >= 0 && sy < halfH) {\n";
        os << "        uint cxA = (tx + 1u) >> 1u;\n";
        os << "        uint cxB = ((tx & 1u) != 0u) ? (cxA - 1u) : (cxA + 1u);\n";
        os << "        uint ba = 1296u + (ty * 10u + cxA) * 2u;\n";
        os << "        uint bb = 1296u + (ty * 10u + cxB) * 2u;\n";
        os << "        uint2 a01 = sMem[ba], a23 = sMem[ba + 1u];\n";
        os << "        uint2 b01 = sMem[bb], b23 = sMem[bb + 1u];\n";
        os << "        half2 xa0,xa1,xa2,xa3,xa4,xa5,xa6,xa7, xb0,xb1,xb2,xb3,xb4,xb5,xb6,xb7;\n";
        os << "        UnpackI8ToH2(uint4(a01.x, a01.y, a23.x, a23.y), xa0,xa1,xa2,xa3,xa4,xa5,xa6,xa7);\n";
        os << "        UnpackI8ToH2(uint4(b01.x, b01.y, b23.x, b23.y), xb0,xb1,xb2,xb3,xb4,xb5,xb6,xb7);\n";
        os << "        const half wA = half(0.75h), wB = half(0.25h);\n";
        os << "        sMem[b + 0u] = uint2(PH2(xa0 * wA + xb0 * wB), PH2(xa1 * wA + xb1 * wB));\n";
        os << "        sMem[b + 1u] = uint2(PH2(xa2 * wA + xb2 * wB), PH2(xa3 * wA + xb3 * wB));\n";
        os << "        sMem[b + 2u] = uint2(PH2(xa4 * wA + xb4 * wB), PH2(xa5 * wA + xb5 * wB));\n";
        os << "        sMem[b + 3u] = uint2(PH2(xa6 * wA + xb6 * wB), PH2(xa7 * wA + xb7 * wB));\n";
        os << "    } else {\n";
        os << "        sMem[b + 0u] = uint2(0u, 0u); sMem[b + 1u] = uint2(0u, 0u);\n";
        os << "        sMem[b + 2u] = uint2(0u, 0u); sMem[b + 3u] = uint2(0u, 0u);\n";
        os << "    }\n";
        os << "}\n";
    } else {
        os << "void LoadScratchElem(uint idx, uint gx16, uint gy16, int halfW, int halfH) {\n";
        os << "    uint ty = idx / 18u;\n";
        os << "    uint tx = idx - ty * 18u;\n";
        os << "    int sx = int(gx16) + int(tx) - 1;\n";
        os << "    int sy = int(gy16) + int(ty) - 1;\n";
        os << "    uint4 v = uint4(0u, 0u, 0u, 0u);\n";
        os << "    if (sx >= 0 && sx < halfW && sy >= 0 && sy < halfH) {\n";
        os << "        v = ScratchBuffer.Load4(" << inBaseOverride << "u + uint(sy + 1) * " << pl.rowStride << "u + uint(sx + 1) * 16u);\n";
        os << "    }\n";
        os << "    uint b = idx * 2u;\n";
        os << "    sMem[b + 0u] = v.xy; sMem[b + 1u] = v.zw;\n";
        os << "}\n";
    }
    os << R"HLSL(
[WaveSize(64)]
[numthreads(256, 1, 1)]
void fsr4_model_v07_fp8_no_scale_postpass(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {
)HLSL";
    if (pl.useInputExposure) {
        os << "    if ((gid.x | gid.y | gtid) == 0u) {\n"
           << "        float rawE0 = r_input_exposure.Load(int3(0, 0, 0));\n"
           << "        rw_auto_exposure_texture[uint2(1, 0)] = (rawE0 == 0.0f) ? 1.0f : rawE0;\n"
           << "    }\n";
    }
    os << R"HLSL(    const uint halfW = uint(int(width) / 2);
    const uint halfH = uint(int(height) / 2);
    const uint lx = gtid & 15u, ly = gtid >> 4;
    const uint hx = gid.x * 16u + lx, hy = gid.y * 16u + ly;

)HLSL";
    if (halfWidth) {
        os << "    if (gtid < 180u) LoadHwCol(gtid, gid.x * 8u, gid.y * 16u, int(halfW), int(halfH));\n"
           << "    GroupMemoryBarrierWithGroupSync();\n"
           << "    ExpandHwHalf(gtid, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));\n"
           << "    if (gtid < 68u) ExpandHwHalf(gtid + 256u, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));\n"
           << "    GroupMemoryBarrierWithGroupSync();\n\n"
           << "    float4 a0 = B1[0], a1 = B1[1], a2 = B1[2], a3 = B1[3];\n"
           << "    [unroll] for (uint dy = 0u; dy < 3u; ++dy) {\n"
           << "        [unroll] for (uint dx = 0u; dx < 3u; ++dx) {\n"
           << "            uint li = ((ly + dy) * 18u + (lx + dx)) * 4u;\n"
           << "            uint2 p0 = sMem[li], p1 = sMem[li + 1u], p2 = sMem[li + 2u], p3 = sMem[li + 3u];\n"
           << "            AccTap16H2(UH2(p0.x), UH2(p0.y), UH2(p1.x), UH2(p1.y), UH2(p2.x), UH2(p2.y), UH2(p3.x), UH2(p3.y), (dy * 3u + dx) * 32u, a0, a1, a2, a3);\n"
           << "        }\n"
           << "    }\n";
    } else {
        os << "    LoadScratchElem(gtid, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));\n"
           << "    if (gtid < 68u) LoadScratchElem(gtid + 256u, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));\n"
           << "    GroupMemoryBarrierWithGroupSync();\n\n"
           << "    float4 a0 = B1[0], a1 = B1[1], a2 = B1[2], a3 = B1[3];\n"
           << "    [unroll] for (uint dy = 0u; dy < 3u; ++dy) {\n"
           << "        [unroll] for (uint dx = 0u; dx < 3u; ++dx) {\n"
           << "            uint li = ((ly + dy) * 18u + (lx + dx)) * 2u;\n"
           << "            uint2 v01 = sMem[li], v23 = sMem[li + 1u];\n"
           << "            AccTap16F(uint4(v01.x, v01.y, v23.x, v23.y), (dy * 3u + dx) * 32u, a0, a1, a2, a3);\n"
           << "        }\n"
           << "    }\n";
    }
    os << "    const float invG1 = " << fLit(invG1) << ";\n";
    os << R"HLSL(    a0 *= invG1; a1 *= invG1; a2 *= invG1; a3 *= invG1;
    const half2 s0 = half2(a0.xy), s1 = half2(a0.zw), s2 = half2(a1.xy), s3 = half2(a1.zw);
    const half2 s4 = half2(a2.xy), s5 = half2(a2.zw), s6 = half2(a3.xy), s7 = half2(a3.zw);
    // Stream W2->W3 in two 16ch halves -> cuts live h VGPRs in half!
)HLSL";
    if (halfWidth) {
        os << "    uint liC = ((ly + 1u) * 18u + (lx + 1u)) * 4u;\n"
           << "    uint2 sp0 = sMem[liC], sp1 = sMem[liC + 1u], sp2 = sMem[liC + 2u], sp3 = sMem[liC + 3u];\n"
           << "    float4 r0 = float4(UH2(sp0.x), UH2(sp0.y)) * IN_S[0] + B3[0];\n"
           << "    float4 r1 = float4(UH2(sp1.x), UH2(sp1.y)) * IN_S[1] + B3[1];\n"
           << "    float4 r2 = float4(UH2(sp2.x), UH2(sp2.y)) * IN_S[2] + B3[2];\n"
           << "    float4 r3 = float4(UH2(sp3.x), UH2(sp3.y)) * IN_S[3] + B3[3];\n";
    } else {
        os << "    uint liC = ((ly + 1u) * 18u + (lx + 1u)) * 2u;\n"
           << "    uint2 sk01 = sMem[liC], sk23 = sMem[liC + 1u];\n"
           << "    float4 r0 = float4(unpack_s8s32(int8_t4_packed(sk01.x))) * IN_S[0] + B3[0];\n"
           << "    float4 r1 = float4(unpack_s8s32(int8_t4_packed(sk01.y))) * IN_S[1] + B3[1];\n"
           << "    float4 r2 = float4(unpack_s8s32(int8_t4_packed(sk23.x))) * IN_S[2] + B3[2];\n"
           << "    float4 r3 = float4(unpack_s8s32(int8_t4_packed(sk23.y))) * IN_S[3] + B3[3];\n";
    }
    os << R"HLSL(    {
        half2 h0 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7,  0u, B2[0].xy);
        half2 h1 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7,  4u, B2[0].zw);
        half2 h2 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7,  8u, B2[1].xy);
        half2 h3 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 12u, B2[1].zw);
        half2 h4 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 16u, B2[2].xy);
        half2 h5 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 20u, B2[2].zw);
        half2 h6 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 24u, B2[3].xy);
        half2 h7 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 28u, B2[3].zw);
        Acc16W3Real(h0,h1,h2,h3,h4,h5,h6,h7, 0u, r0, r1, r2, r3);
    }
    {
        half2 h0 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 32u, B2[4].xy);
        half2 h1 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 36u, B2[4].zw);
        half2 h2 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 40u, B2[5].xy);
        half2 h3 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 44u, B2[5].zw);
        half2 h4 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 48u, B2[6].xy);
        half2 h5 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 52u, B2[6].zw);
        half2 h6 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 56u, B2[7].xy);
        half2 h7 = Conv16to2ReLU(s0,s1,s2,s3,s4,s5,s6,s7, 60u, B2[7].zw);
        Acc16W3Real(h0,h1,h2,h3,h4,h5,h6,h7, 2u, r0, r1, r2, r3);
    }
    const half2 t0 = half2(r0.xy), t1 = half2(r0.zw), t2 = half2(r1.xy), t3 = half2(r1.zw);
    const half2 t4 = half2(r2.xy), t5 = half2(r2.zw), t6 = half2(r3.xy), t7 = half2(r3.zw);

    // Write rw_recurrent_0 EARLY before LDS color barrier -> frees 16 VGPRs across barrier!
    if (hx < halfW && hy < halfH) {
        rw_recurrent_0[uint2((hx << 1) | 0u, (hy << 1) | 0u)] = half4(1.0f / (exp2(Conv16to4W4F(t0,t1,t2,t3,t4,t5,t6,t7,  0u, B4_REC[0])) + 1.0f));
        rw_recurrent_0[uint2((hx << 1) | 1u, (hy << 1) | 0u)] = half4(1.0f / (exp2(Conv16to4W4F(t0,t1,t2,t3,t4,t5,t6,t7, 16u, B4_REC[1])) + 1.0f));
        rw_recurrent_0[uint2((hx << 1) | 0u, (hy << 1) | 1u)] = half4(1.0f / (exp2(Conv16to4W4F(t0,t1,t2,t3,t4,t5,t6,t7, 32u, B4_REC[2])) + 1.0f));
        rw_recurrent_0[uint2((hx << 1) | 1u, (hy << 1) | 1u)] = half4(1.0f / (exp2(Conv16to4W4F(t0,t1,t2,t3,t4,t5,t6,t7, 48u, B4_REC[3])) + 1.0f));
    }
    // Keep only half4 k0..k3 (8 VGPRs total!) live across LDS color barrier!
    const half4 k0 = half4(Conv16to4W4F(t0,t1,t2,t3,t4,t5,t6,t7,  8u, B4_KER[0]));
    const half4 k1 = half4(Conv16to4W4F(t0,t1,t2,t3,t4,t5,t6,t7, 24u, B4_KER[1]));
    const half4 k2 = half4(Conv16to4W4F(t0,t1,t2,t3,t4,t5,t6,t7, 40u, B4_KER[2]));
    const half4 k3 = half4(Conv16to4W4F(t0,t1,t2,t3,t4,t5,t6,t7, 56u, B4_KER[3]));

)HLSL";
    if (pl.colorSpace == 0) {
        if (pl.useInputExposure) {
            os << "    float rawExp    = r_input_exposure.Load(int3(0, 0, 0));\n"
               << "    float expGain   = ((rawExp == 0.0f) ? 1.0f : rawExp) / preExposure;\n"
               << "    float exp150    = expGain * 150.0f;\n"
               << "    float invExp150 = asfloat(0x3BDA740Eu) / expGain;\n";
        } else {
            os << "    float expGain   = r_auto_exposure_texture.Load(int3(0, 0, 0)) / preExposure;\n"
               << "    float exp150    = expGain * 150.0f;\n"
               << "    float invExp150 = asfloat(0x3BDA740Eu) / expGain;\n";
        }
    } else if (pl.colorSpace == 2 || pl.colorSpace == 3) {
        os << "    float invExp150 = asfloat(0x3BDA740Eu);\n";
    }
    os << R"HLSL(    const float K_LOG_SCALE = asfloat(0x3DA6A830u);
    const float K_GAUSS     = asfloat(0xC050FDD8u);
    const float K_INV_LOG   = asfloat(0x41449E88u);

    int ox0 = int(gid.x * 32u), oy0 = int(gid.y * 32u);
    int lrMinX = int(round((float(ox0) + 0.5f) * inv_scale.x + (jitter.x - 0.5f))) - 1;
    int lrMinY = int(round((float(oy0) + 0.5f) * inv_scale.y + (jitter.y - 0.5f))) - 1;
    int lrMaxX = int(round((float(ox0 + 31) + 0.5f) * inv_scale.x + (jitter.x - 0.5f))) + 1;
    int lrMaxY = int(round((float(oy0 + 31) + 0.5f) * inv_scale.y + (jitter.y - 0.5f))) + 1;
    int lrW = lrMaxX - lrMinX + 1, lrH = lrMaxY - lrMinY + 1, totLr = lrW * lrH;
    bool useColorLds = (lrW > 0 && lrH > 0 && totLr <= 1168);

    GroupMemoryBarrierWithGroupSync();
    if (useColorLds) {
        int maxLrX = int(width_lr) - 1, maxLrY = int(height_lr) - 1;
        for (int idx = int(gtid); idx < totLr; idx += 256) {
            int cy = idx / lrW, cx = idx - cy * lrW;
            int sx = clamp(lrMinX + cx, 0, maxLrX), sy = clamp(lrMinY + cy, 0, maxLrY);
            float3 rawC = r_input_color.Load(int3(sx, sy, 0));
)HLSL";
    if (pl.colorSpace == 1) {
        os << "            float3 tc = rawC;\n";
    } else if (pl.colorSpace == 2) {
        os << "            float3 linHi = exp2(log2(max((rawC + 0.055f) * (1.0f / 1.055f), 1e-7f)) * 2.4f);\n"
           << "            float3 linLo = rawC * (1.0f / 12.92f);\n"
           << "            float3 linC  = float3(rawC.x < 0.04045f ? linLo.x : linHi.x, rawC.y < 0.04045f ? linLo.y : linHi.y, rawC.z < 0.04045f ? linLo.z : linHi.z);\n"
           << "            float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else if (pl.colorSpace == 3) {
        os << "            float3 pqP  = exp2(log2(max(saturate(rawC), 1e-7f)) * (1.0f / 78.84375f));\n"
           << "            float3 linC = max(exp2(log2(max(max(pqP - 0.8359375f, 0.0f) / max(18.8515625f - 18.6875f * pqP, 1e-7f), 1e-7f)) * (1.0f / 0.1593017578125f)) * (10000.0f / 300.0f), 0.0f);\n"
           << "            float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else {
        os << "            float3 tc = max(log2(rawC * exp150 + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    }
    os << R"HLSL(            sMem[idx] = uint2(uint(asuint16(half(tc.x))) | (uint(asuint16(half(tc.y))) << 16u),
                              uint(asuint16(half(tc.z))));
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (hx >= halfW || hy >= halfH) return;
    int maxLrX = int(width_lr) - 1, maxLrY = int(height_lr) - 1;
    const half4 spKer[4] = { k0, k1, k2, k3 };

    if (useColorLds) {
        [unroll] for (uint sp = 0u; sp < 4u; ++sp) {
            uint ox = (hx << 1) | (sp & 1u), oy = (hy << 1) | (sp >> 1);
            float4 kp = float4(spKer[sp]);
            float rho = 1.0f - 2.0f * rcp(exp2(kp.x) + 1.0f);
            float gx  = 2.0f / (exp2(kp.y) + 1.0f);
            float gy  = 2.0f / (exp2(kp.z) + 1.0f);
            float gx2 = (gx * gx) * K_GAUSS, gy2 = (gy * gy) * K_GAUSS;
            float cxy = ((rho * 2.0f) * gx * gy) * K_GAUSS;

            float cx = (float(ox) + 0.5f) * inv_scale.x + (jitter.x - 0.5f);
            float cy = (float(oy) + 0.5f) * inv_scale.y + (jitter.y - 0.5f);
            int ix = int(round(cx)), iy = int(round(cy));
            float fx0 = (float(uint(ix - 1)) - cx) * scale.x;
            float fx1 = (float(uint(ix    )) - cx) * scale.x;
            float fx2 = (float(uint(ix + 1)) - cx) * scale.x;
            float fx0_g = fx0 * gx2, fx1_g = fx1 * gx2, fx2_g = fx2 * gx2;

            float3 sumC = float3(0.0f, 0.0f, 0.0f);
            float  sumW = 0.0f;
            int rowBase = (iy - 1 - lrMinY) * lrW + (ix - 1 - lrMinX);
            [unroll] for (int ky = -1; ky <= 1; ++ky) {
                float fy = (float(uint(iy + ky)) - cy) * scale.y;
                float fy_cxy = fy * cxy, fy2_g = (fy * fy) * gy2;
                float w0 = exp2((fy_cxy + fx0_g) * fx0 + fy2_g);
                float3 c0 = UnpackH3(sMem[rowBase]);
                float w1 = exp2((fy_cxy + fx1_g) * fx1 + fy2_g);
                float3 c1 = UnpackH3(sMem[rowBase + 1]);
                float w2 = exp2((fy_cxy + fx2_g) * fx2 + fy2_g);
                float3 c2 = UnpackH3(sMem[rowBase + 2]);
                sumC += c0 * w0 + c1 * w1 + c2 * w2;
                sumW += w0 + w1 + w2;
                rowBase += lrW;
            }
            float3 upC = sumC * (1.0f / sumW);
            float alpha = 1.0f / (exp2(kp.w) + 1.0f);
            float3 repC = float3(r_reprojected_color.Load(int3(ox, oy, 0)));
            float3 histC = repC * alpha + (1.0f - alpha) * upC;
            rw_history_color[uint2(ox, oy)] = histC;
            float3 outC = histC;
)HLSL";
    if (pl.colorSpace == 0) {
        os << "            if (rcas_enabled == 0u) outC = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n";
    } else if (pl.colorSpace == 2) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 srHi = 1.055f * exp2(log2(max(linO, 1e-7f)) * (1.0f / 2.4f)) - 0.055f;\n"
           << "                float3 srLo = linO * 12.92f;\n"
           << "                outC = float3(linO.x < 0.0031308f ? srLo.x : srHi.x, linO.y < 0.0031308f ? srLo.y : srHi.y, linO.z < 0.0031308f ? srLo.z : srHi.z);\n"
           << "            }\n";
    } else if (pl.colorSpace == 3) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 pqY  = exp2(log2(max(saturate(linO * (300.0f / 10000.0f)), 1e-7f)) * 0.1593017578125f);\n"
           << "                outC = max(exp2(log2(max((0.8359375f + 18.8515625f * pqY) / (1.0f + 18.6875f * pqY), 1e-7f)) * 78.84375f), 0.0f);\n"
           << "            }\n";
    }
    os << R"HLSL(            rw_mlsr_output_color[uint2(ox, oy)] = min(max(outC, 0.0f), 64000.0f);
        }
    } else {
        [unroll] for (uint sp = 0u; sp < 4u; ++sp) {
            uint ox = (hx << 1) | (sp & 1u), oy = (hy << 1) | (sp >> 1);
            float4 kp = float4(spKer[sp]);
            float rho = 1.0f - 2.0f * rcp(exp2(kp.x) + 1.0f);
            float gx  = 2.0f / (exp2(kp.y) + 1.0f);
            float gy  = 2.0f / (exp2(kp.z) + 1.0f);
            float gx2 = (gx * gx) * K_GAUSS, gy2 = (gy * gy) * K_GAUSS;
            float cxy = ((rho * 2.0f) * gx * gy) * K_GAUSS;

            float cx = (float(ox) + 0.5f) * inv_scale.x + (jitter.x - 0.5f);
            float cy = (float(oy) + 0.5f) * inv_scale.y + (jitter.y - 0.5f);
            int ix = int(round(cx)), iy = int(round(cy));
            float3 sumC = float3(0.0f, 0.0f, 0.0f);
            float  sumW = 0.0f;
            [loop] for (int ky = -1; ky <= 1; ++ky) {
                int sy = clamp(iy + ky, 0, maxLrY);
                float fy = (float(uint(iy + ky)) - cy) * scale.y;
                float fy_cxy = fy * cxy, fy2_g = (fy * fy) * gy2;
                [unroll] for (int kx = -1; kx <= 1; ++kx) {
                    int sx = clamp(ix + kx, 0, maxLrX);
                    float fx = (float(uint(ix + kx)) - cx) * scale.x;
                    float w = exp2((fy_cxy + fx * gx2) * fx + fy2_g);
                    float3 rawC = r_input_color.Load(int3(sx, sy, 0));
)HLSL";
    if (pl.colorSpace == 1) {
        os << "                    float3 tc = rawC;\n";
    } else if (pl.colorSpace == 2) {
        os << "                    float3 linHi = exp2(log2(max((rawC + 0.055f) * (1.0f / 1.055f), 1e-7f)) * 2.4f);\n"
           << "                    float3 linLo = rawC * (1.0f / 12.92f);\n"
           << "                    float3 linC  = float3(rawC.x < 0.04045f ? linLo.x : linHi.x, rawC.y < 0.04045f ? linLo.y : linHi.y, rawC.z < 0.04045f ? linLo.z : linHi.z);\n"
           << "                    float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else if (pl.colorSpace == 3) {
        os << "                    float3 pqP  = exp2(log2(max(saturate(rawC), 1e-7f)) * (1.0f / 78.84375f));\n"
           << "                    float3 linC = max(exp2(log2(max(max(pqP - 0.8359375f, 0.0f) / max(18.8515625f - 18.6875f * pqP, 1e-7f), 1e-7f)) * (1.0f / 0.1593017578125f)) * (10000.0f / 300.0f), 0.0f);\n"
           << "                    float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else {
        os << "                    float3 tc = max(log2(rawC * exp150 + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    }
    os << R"HLSL(                    sumC += tc * w; sumW += w;
                }
            }
            float3 upC = sumC * (1.0f / sumW);
            float alpha = 1.0f / (exp2(kp.w) + 1.0f);
            float3 repC = float3(r_reprojected_color.Load(int3(ox, oy, 0)));
            float3 histC = repC * alpha + (1.0f - alpha) * upC;
            rw_history_color[uint2(ox, oy)] = histC;
            float3 outC = histC;
)HLSL";
    if (pl.colorSpace == 0) {
        os << "            if (rcas_enabled == 0u) outC = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n";
    } else if (pl.colorSpace == 2) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 srHi = 1.055f * exp2(log2(max(linO, 1e-7f)) * (1.0f / 2.4f)) - 0.055f;\n"
           << "                float3 srLo = linO * 12.92f;\n"
           << "                outC = float3(linO.x < 0.0031308f ? srLo.x : srHi.x, linO.y < 0.0031308f ? srLo.y : srHi.y, linO.z < 0.0031308f ? srLo.z : srHi.z);\n"
           << "            }\n";
    } else if (pl.colorSpace == 3) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 pqY  = exp2(log2(max(saturate(linO * (300.0f / 10000.0f)), 1e-7f)) * 0.1593017578125f);\n"
           << "                outC = max(exp2(log2(max((0.8359375f + 18.8515625f * pqY) / (1.0f + 18.6875f * pqY), 1e-7f)) * 78.84375f), 0.0f);\n"
           << "            }\n";
    }
    os << R"HLSL(            rw_mlsr_output_color[uint2(ox, oy)] = min(max(outC, 0.0f), 64000.0f);
        }
    }
}
)HLSL";
    std::string body = os.str();
    if (enableAlphaGuard) {
        const std::string guardCode =
            "            float3 repC = float3(r_reprojected_color.Load(int3(ox, oy, 0)));\n"
            "            if (reset == 0u) {\n"
            "                float3 ex = max(cMin - repC, 0.0f) + max(repC - cMax, 0.0f);\n"
            "                float oob = max(ex.x, max(ex.y, ex.z));\n"
            "                float span = length(cMax - cMin);\n"
            "                float edgeGate = saturate((span - 0.04f) * 8.333333f);\n"
            "                float netGate  = saturate((alpha - 0.30f) * 4.0f);\n"
            "                float cons = exp2(-129.8426f * oob);\n"
            "                alpha = lerp(alpha, max(alpha, 0.95f), edgeGate * netGate * cons);\n"
            "            }\n";
        const std::string ldsSum = "float3 sumC = float3(0.0f, 0.0f, 0.0f);\n            float  sumW = 0.0f;\n            int rowBase =";
        size_t p1 = body.find(ldsSum);
        if (p1 == std::string::npos) return false;
        body.replace(p1, ldsSum.size(), "float3 sumC = float3(0.0f, 0.0f, 0.0f);\n            float3 cMin = float3(1e9f, 1e9f, 1e9f), cMax = float3(-1e9f, -1e9f, -1e9f);\n            float  sumW = 0.0f;\n            int rowBase =");
        const std::string ldsAcc = "sumC += c0 * w0 + c1 * w1 + c2 * w2;";
        size_t p2 = body.find(ldsAcc);
        if (p2 == std::string::npos) return false;
        body.replace(p2, ldsAcc.size(), "cMin = min(cMin, min(c0, min(c1, c2)));\n                cMax = max(cMax, max(c0, max(c1, c2)));\n                sumC += c0 * w0 + c1 * w1 + c2 * w2;");
        const std::string fbSum = "float3 sumC = float3(0.0f, 0.0f, 0.0f);\n            float  sumW = 0.0f;\n            [loop]";
        size_t p3 = body.find(fbSum);
        if (p3 == std::string::npos) return false;
        body.replace(p3, fbSum.size(), "float3 sumC = float3(0.0f, 0.0f, 0.0f);\n            float3 cMin = float3(1e9f, 1e9f, 1e9f), cMax = float3(-1e9f, -1e9f, -1e9f);\n            float  sumW = 0.0f;\n            [loop]");
        const std::string fbAcc = "sumC += tc * w; sumW += w;";
        size_t p4 = body.find(fbAcc);
        if (p4 == std::string::npos) return false;
        body.replace(p4, fbAcc.size(), "cMin = min(cMin, tc); cMax = max(cMax, tc);\n                    sumC += tc * w; sumW += w;");
        const std::string repLine = "            float3 repC = float3(r_reprojected_color.Load(int3(ox, oy, 0)));\n";
        int nRep = 0; size_t pos = 0;
        while ((pos = body.find(repLine, pos)) != std::string::npos) {
            body.replace(pos, repLine.size(), guardCode);
            pos += guardCode.size();
            nRep++;
        }
        if (nRep != 2) return false;
    }
    return writeTextFile(outPath, body);
}

// FSR4- Half-Width (2x1) Postpass: built on exact sMem[1168] (9.1 KB LDS, full FSR4+ occupancy!)
// Loads 18x10 raw int8 into sMem[808..1167], expands directly to 18x18 packed int8 in sMem[0..647]
// using integer 3:1 bilinear blending, then reuses the EXACT FSR4+ AccTap16F + W2/W3/W4 + AlphaGuard D!
static inline bool generatePostpassHwFP16HLSL(const NoExcuseModel& nm, const PassLayout& pl, const std::string& outPath, uint32_t inBaseOverride = 0u, bool enableAlphaGuard = true) {
    if (!generatePostpassFP16HLSL(nm, pl, outPath, inBaseOverride, false, enableAlphaGuard)) return false;
    std::string src;
    { std::ifstream f(outPath); if (!f) return false; src.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()); }
    size_t lStart = src.find("void LoadScratchElem(");
    size_t lEnd   = src.find("\n[WaveSize(64)]", lStart);
    if (lStart == std::string::npos || lEnd == std::string::npos || lEnd <= lStart) return false;
    std::ostringstream fn;
    fn << "void LoadHwRaw(uint idx, uint gx8, uint gy16, int halfW, int halfH) {\n"
       << "    uint ty = idx / 10u, cx = idx - ty * 10u;\n"
       << "    int sy = int(gy16) + int(ty) - 1;\n"
       << "    int hwW = (halfW + 1) >> 1;\n"
       << "    uint4 v = uint4(0u, 0u, 0u, 0u);\n"
       << "    if (sy >= 0 && sy < halfH && hwW > 0) {\n"
       << "        int hwX = clamp(int(gx8) + int(cx) - 1, 0, hwW - 1);\n"
       << "        v = ScratchBuffer.Load4(" << inBaseOverride << "u + uint(sy + 1) * " << pl.rowStride << "u + uint(hwX + 1) * 16u);\n"
       << "    }\n"
       << "    uint b = 808u + idx * 2u;\n"
       << "    sMem[b + 0u] = v.xy; sMem[b + 1u] = v.zw;\n"
       << "}\n"
       << "uint BlendI8_31(uint pA, uint pB) {\n"
       << "    int4 a = unpack_s8s32(int8_t4_packed(pA));\n"
       << "    int4 b = unpack_s8s32(int8_t4_packed(pB));\n"
       << "    return uint(pack_clamp_s8((a * 3 + b + 2) >> 2));\n"
       << "}\n"
       << "void ExpandHwToI8(uint idx, uint gx16, uint gy16, int halfW, int halfH) {\n"
       << "    uint ty = idx / 18u, tx = idx - ty * 18u;\n"
       << "    int sx = int(gx16) + int(tx) - 1, sy = int(gy16) + int(ty) - 1;\n"
       << "    uint b = idx * 2u;\n"
       << "    if (sx >= 0 && sx < halfW && sy >= 0 && sy < halfH) {\n"
       << "        uint cxA = (tx + 1u) >> 1u, cxB = ((tx & 1u) != 0u) ? (cxA - 1u) : (cxA + 1u);\n"
       << "        uint iA = 808u + (ty * 10u + cxA) * 2u;\n"
       << "        uint iB = 808u + (ty * 10u + cxB) * 2u;\n"
       << "        { uint2 a = sMem[iA], c = sMem[iB];\n"
       << "          sMem[b + 0u] = uint2(BlendI8_31(a.x, c.x), BlendI8_31(a.y, c.y)); }\n"
       << "        { uint2 a = sMem[iA + 1u], c = sMem[iB + 1u];\n"
       << "          sMem[b + 1u] = uint2(BlendI8_31(a.x, c.x), BlendI8_31(a.y, c.y)); }\n"
       << "    } else {\n"
       << "        sMem[b + 0u] = uint2(0u, 0u); sMem[b + 1u] = uint2(0u, 0u);\n"
       << "    }\n"
       << "}\n";
    src.replace(lStart, lEnd - lStart, fn.str());
    const std::string oldCall =
        "LoadScratchElem(gtid, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));\n"
        "    if (gtid < 68u) LoadScratchElem(gtid + 256u, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));";
    size_t cPos = src.find(oldCall);
    if (cPos == std::string::npos) return false;
    const std::string newCall =
        "if (gtid < 180u) LoadHwRaw(gtid, gid.x * 8u, gid.y * 16u, int(halfW), int(halfH));\n"
        "    GroupMemoryBarrierWithGroupSync();\n"
        "    ExpandHwToI8(gtid, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));\n"
        "    if (gtid < 68u) ExpandHwToI8(gtid + 256u, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));";
    src.replace(cPos, oldCall.size(), newCall);
    return writeTextFile(outPath, src);
}

// FSR4- Lite Quarter 2x2 Postpass: built on exact sMem[1168] (9.1 KB LDS, full FSR4+ occupancy!)
// Loads 10x10 raw int8 into sMem[968..1167], expands directly to 18x18 packed int8 in sMem[0..647]
// using integer 9:3:3:1 bilinear blending, then reuses the EXACT FSR4+ AccTap16F + W2/W3/W4 + AlphaGuard D!
static inline bool generatePostpassQtrFP16HLSL(const NoExcuseModel& nm, const PassLayout& pl, const std::string& outPath, uint32_t inBaseOverride = 0u, bool enableAlphaGuard = true) {
    if (!generatePostpassFP16HLSL(nm, pl, outPath, inBaseOverride, false, enableAlphaGuard)) return false;
    std::string src;
    { std::ifstream f(outPath); if (!f) return false; src.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()); }
    size_t lStart = src.find("void LoadScratchElem(");
    size_t lEnd   = src.find("\n[WaveSize(64)]", lStart);
    if (lStart == std::string::npos || lEnd == std::string::npos || lEnd <= lStart) return false;
    std::ostringstream fn;
    fn << "void LoadQtrRaw(uint idx, uint qgx, uint qgy, int halfW, int halfH) {\n"
       << "    uint ty = idx / 10u, cx = idx - ty * 10u;\n"
       << "    int qW = (halfW + 1) >> 1, qH = (halfH + 1) >> 1;\n"
       << "    int qx = clamp(int(qgx) + int(cx) - 1, 0, max(qW - 1, 0));\n"
       << "    int qy = clamp(int(qgy) + int(ty) - 1, 0, max(qH - 1, 0));\n"
       << "    uint4 v = ScratchBuffer.Load4(" << inBaseOverride << "u + uint(qy + 1) * " << pl.rowStride << "u + uint(qx + 1) * 16u);\n"
       << "    uint b = 968u + idx * 2u;\n"
       << "    sMem[b + 0u] = v.xy; sMem[b + 1u] = v.zw;\n"
       << "}\n"
       << "uint BlendI8_9331(uint p00, uint p10, uint p01, uint p11) {\n"
       << "    int4 a = unpack_s8s32(int8_t4_packed(p00));\n"
       << "    int4 b = unpack_s8s32(int8_t4_packed(p10));\n"
       << "    int4 c = unpack_s8s32(int8_t4_packed(p01));\n"
       << "    int4 d = unpack_s8s32(int8_t4_packed(p11));\n"
       << "    return uint(pack_clamp_s8((a * 9 + b * 3 + c * 3 + d + 8) >> 4));\n"
       << "}\n"
       << "void ExpandQtrToI8(uint idx, uint gx16, uint gy16, int halfW, int halfH) {\n"
       << "    uint ty = idx / 18u, tx = idx - ty * 18u;\n"
       << "    int sx = int(gx16) + int(tx) - 1, sy = int(gy16) + int(ty) - 1;\n"
       << "    uint b = idx * 2u;\n"
       << "    if (sx >= 0 && sx < halfW && sy >= 0 && sy < halfH) {\n"
       << "        uint cxA = (tx + 1u) >> 1u, cxB = ((tx & 1u) != 0u) ? (cxA - 1u) : (cxA + 1u);\n"
       << "        uint cyA = (ty + 1u) >> 1u, cyB = ((ty & 1u) != 0u) ? (cyA - 1u) : (cyA + 1u);\n"
       << "        uint i00 = 968u + (cyA * 10u + cxA) * 2u;\n"
       << "        uint i10 = 968u + (cyA * 10u + cxB) * 2u;\n"
       << "        uint i01 = 968u + (cyB * 10u + cxA) * 2u;\n"
       << "        uint i11 = 968u + (cyB * 10u + cxB) * 2u;\n"
       << "        { uint2 a = sMem[i00], c = sMem[i10], e = sMem[i01], g = sMem[i11];\n"
       << "          sMem[b + 0u] = uint2(BlendI8_9331(a.x, c.x, e.x, g.x), BlendI8_9331(a.y, c.y, e.y, g.y)); }\n"
       << "        { uint2 a = sMem[i00+1u], c = sMem[i10+1u], e = sMem[i01+1u], g = sMem[i11+1u];\n"
       << "          sMem[b + 1u] = uint2(BlendI8_9331(a.x, c.x, e.x, g.x), BlendI8_9331(a.y, c.y, e.y, g.y)); }\n"
       << "    } else {\n"
       << "        sMem[b + 0u] = uint2(0u, 0u); sMem[b + 1u] = uint2(0u, 0u);\n"
       << "    }\n"
       << "}\n";
    src.replace(lStart, lEnd - lStart, fn.str());
    const std::string oldCall =
        "LoadScratchElem(gtid, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));\n"
        "    if (gtid < 68u) LoadScratchElem(gtid + 256u, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));";
    size_t cPos = src.find(oldCall);
    if (cPos == std::string::npos) return false;
    const std::string newCall =
        "if (gtid < 100u) LoadQtrRaw(gtid, gid.x * 8u, gid.y * 8u, int(halfW), int(halfH));\n"
        "    GroupMemoryBarrierWithGroupSync();\n"
        "    ExpandQtrToI8(gtid, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));\n"
        "    if (gtid < 68u) ExpandQtrToI8(gtid + 256u, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));";
    src.replace(cPos, oldCall.size(), newCall);
    return writeTextFile(outPath, src);
}

// ============================================================================
// 16. RDNA 3 HARDWARE FP16 MATRIX-CORE (WMMA 0x51000528, 101.8 TFLOPS) POSTPASS
//     Wave32 v_wmma_f32_16x16x16_f16 + VGPR Diet (early rec store, half4 spKer, streamed W2->W3)
//     + 9 KB Dual-Reuse LDS + Folded exp2 + All 4 Color Spaces (0 alloca, 30 WMMAs / 32 px!)
// ============================================================================
static inline bool generatePostpassWmmaFP16HLSL(const NoExcuseModel& nm, const PassLayout& pl, const std::string& outPath, uint32_t inBaseOverride = 0u) {
    const auto& fb = nm.pp_f16;
    float maxW1 = 1e-7f;
    for (int t = 0; t < 9; ++t)
        for (int oc = 0; oc < 16; ++oc)
            for (int ic = 0; ic < 16; ++ic) {
                float v = fabsf(fb.raw.w1.w[(t * 16 + oc) * 16 + ic] * fb.inS[ic]);
                if (v > maxW1) maxW1 = v;
            }
    float G1 = 64.0f;
    while (G1 > 1.0f && maxW1 * G1 > 16384.0f) G1 *= 0.5f;
    float invG1 = 1.0f / G1;

    // Pack weights for WMMA A matrix: [tile][m=0..15][k=0..15 -> 8 uints = 2 uint4s]
    std::vector<uint32_t> w1Flat(9 * 16 * 8), w2Flat(2 * 16 * 8), w3Flat(2 * 16 * 8), w4Flat(2 * 16 * 8);
    for (int t = 0; t < 9; ++t)
        for (int oc = 0; oc < 16; ++oc) {
            float tmp[16];
            for (int ic = 0; ic < 16; ++ic) tmp[ic] = fb.raw.w1.w[(t * 16 + oc) * 16 + ic] * fb.inS[ic] * G1;
            pack16_f16_u32(tmp, &w1Flat[(t * 16 + oc) * 8]);
        }
    for (int ob = 0; ob < 2; ++ob)
        for (int oc = 0; oc < 16; ++oc)
            pack16_f16_u32(&fb.raw.w2.w[(ob * 16 + oc) * 16], &w2Flat[(ob * 16 + oc) * 8]);
    for (int ib = 0; ib < 2; ++ib)
        for (int oc = 0; oc < 16; ++oc)
            pack16_f16_u32(&fb.raw.w3.w[oc * 32 + ib * 16], &w3Flat[(ib * 16 + oc) * 8]);

    // Pre-fold exp2 logit gains into W4 FP16 weights & B4 FP32 biases
    std::vector<float> b4All(32), b1Boost(16);
    for (int sp = 0; sp < 4; ++sp) {
        for (int k = 0; k < 8; ++k) {
            int r = sp * 8 + k;
            float lg = (k == 4) ? +2.8853900817779268f : -1.4426950408889634f;
            float tmp[16];
            for (int ic = 0; ic < 16; ++ic) tmp[ic] = nm.pp_w4_f16.w[r * 16 + ic] * lg;
            pack16_f16_u32(tmp, &w4Flat[r * 8]);
            b4All[r] = nm.pp_w4_f16.b[r] * lg;
        }
    }
    for (int c = 0; c < 16; ++c) b1Boost[c] = fb.raw.w1.b[c] * G1;

    auto emitEvOd = [&](std::ostringstream& os, const char* name, const std::vector<float>& b, int nBlocks) {
        std::vector<float> eo(nBlocks * 2 * 8);
        for (int blk = 0; blk < nBlocks; ++blk)
            for (int i = 0; i < 8; ++i) {
                eo[(blk * 2 + 0) * 8 + i] = b[blk * 16 + i * 2 + 0];
                eo[(blk * 2 + 1) * 8 + i] = b[blk * 16 + i * 2 + 1];
            }
        emitConstF4Array(os, name, eo);
    };

    std::ostringstream os;
    os << "// NoExcuse-SR v2.1 RDNA 3 Hardware FP16 WMMA (0x51000528, 101.8 TFLOPS) + VGPR-Diet + 9 KB LDS postpass (rowStride=" << pl.rowStride << ")\n";
    os << R"HLSL(cbuffer MLSR_Optimized_Constants : register(b1) {
    float2 inv_size;
    float2 scale;
    float2 inv_scale;
    float2 jitter;
    float2 mv_scale;
    float2 tex_size;
    float2 max_renderSize;
    float2 fMotionVectorJitterCancellation;
    uint   width;
    uint   height;
    uint   reset;
    uint   width_lr;
    uint   height_lr;
    float  preExposure;
    float  previous_preExposure;
    uint   rcas_enabled;
    float  rcas_sharpness;
    float  pad;
};

Texture2D<float3>   r_input_color           : register(t3);
Texture2D<half3>    r_reprojected_color     : register(t9);
)HLSL";
    if (pl.useInputExposure) {
        os << "Texture2D<float>    r_input_exposure        : register(t6);\n";
        os << "RWTexture2D<float>  rw_auto_exposure_texture: register(u9);\n";
    } else if (pl.colorSpace == 0) {
        os << "Texture2D<float>    r_auto_exposure_texture : register(t17);\n";
    }
    os << R"HLSL(RWByteAddressBuffer ScratchBuffer           : register(u13);
RWTexture2D<float3> rw_history_color        : register(u1);
RWTexture2D<float3> rw_mlsr_output_color    : register(u2);
RWTexture2D<half4>  rw_recurrent_0          : register(u6);
RWByteAddressBuffer AmdExtD3DShaderIntrinsicsUAV : register(u0, space2147420894);

groupshared uint sMem[2336];

)HLSL";
    emitConstU4Array(os, "W1", w1Flat);
    emitConstU4Array(os, "W2", w2Flat);
    emitConstU4Array(os, "W3", w3Flat);
    emitConstU4Array(os, "W4", w4Flat);
    emitEvOd(os, "B1", b1Boost, 1);
    emitEvOd(os, "B2", fb.raw.w2.b, 2);
    emitEvOd(os, "B3", fb.raw.w3.b, 1);
    emitEvOd(os, "B4", b4All, 2);
    emitConstF4Array(os, "IN_S", fb.inS);

    os << R"HLSL(
float3 UnpackH3(uint u0, uint u1) {
    return float3(float(asfloat16(uint16_t(u0 & 0xFFFFu))),
                  float(asfloat16(uint16_t(u0 >> 16u))),
                  float(asfloat16(uint16_t(u1 & 0xFFFFu))));
}
uint AmdExtOp(uint op, uint a, uint b) {
    uint prev;
    AmdExtD3DShaderIntrinsicsUAV.InterlockedCompareExchange(op, a, b, prev);
    return prev;
}
struct AccF { float4 lo, hi; };
struct MatF { uint4 a0, a1; };
AccF WmmaF16(MatF A, MatF B, AccF C) {
    AmdExtOp(0x50010028u, A.a0.x, A.a0.y); AmdExtOp(0x50010128u, A.a0.z, A.a0.w);
    AmdExtOp(0x50011028u, A.a1.x, A.a1.y); AmdExtOp(0x50011128u, A.a1.z, A.a1.w);
    AmdExtOp(0x50020028u, B.a0.x, B.a0.y); AmdExtOp(0x50020128u, B.a0.z, B.a0.w);
    AmdExtOp(0x50021028u, B.a1.x, B.a1.y); AmdExtOp(0x50021128u, B.a1.z, B.a1.w);
    AmdExtOp(0x50030028u, asuint(C.lo.x), asuint(C.lo.y)); AmdExtOp(0x50030128u, asuint(C.lo.z), asuint(C.lo.w));
    AmdExtOp(0x50031028u, asuint(C.hi.x), asuint(C.hi.y)); AmdExtOp(0x50031128u, asuint(C.hi.z), asuint(C.hi.w));
    AmdExtOp(0x51000528u, 0u, 0u);
    AccF o;
    o.lo.x = asfloat(AmdExtOp(0x52000028u, 0u, 0u)); o.lo.y = asfloat(AmdExtOp(0x52000128u, 0u, 0u));
    o.lo.z = asfloat(AmdExtOp(0x52000228u, 0u, 0u)); o.lo.w = asfloat(AmdExtOp(0x52000328u, 0u, 0u));
    o.hi.x = asfloat(AmdExtOp(0x52001028u, 0u, 0u)); o.hi.y = asfloat(AmdExtOp(0x52001128u, 0u, 0u));
    o.hi.z = asfloat(AmdExtOp(0x52001228u, 0u, 0u)); o.hi.w = asfloat(AmdExtOp(0x52001328u, 0u, 0u));
    return o;
}
uint pk2(float a, float b) {
    return uint(asuint16(half(a))) | (uint(asuint16(half(b))) << 16u);
}
MatF UnpackI8ToMatF(uint4 v) {
    int4 i0 = unpack_s8s32(int8_t4_packed(v.x)), i1 = unpack_s8s32(int8_t4_packed(v.y));
    int4 i2 = unpack_s8s32(int8_t4_packed(v.z)), i3 = unpack_s8s32(int8_t4_packed(v.w));
    MatF m;
    m.a0 = uint4(pk2(i0.x, i0.y), pk2(i0.z, i0.w), pk2(i1.x, i1.y), pk2(i1.z, i1.w));
    m.a1 = uint4(pk2(i2.x, i2.y), pk2(i2.z, i2.w), pk2(i3.x, i3.y), pk2(i3.z, i3.w));
    return m;
}
MatF InterleaveAccToMatF(AccF a, uint peer, uint hw, bool doRelu) {
    float4 l = doRelu ? max(a.lo, 0.0f) : a.lo;
    float4 h = doRelu ? max(a.hi, 0.0f) : a.hi;
    uint4 p = uint4(pk2(l.x, l.y), pk2(l.z, l.w), pk2(h.x, h.y), pk2(h.z, h.w));
    uint4 q = uint4(WaveReadLaneAt(p.x, peer), WaveReadLaneAt(p.y, peer), WaveReadLaneAt(p.z, peer), WaveReadLaneAt(p.w, peer));
    uint4 ev = (hw == 0u) ? p : q;
    uint4 od = (hw == 0u) ? q : p;
    MatF m;
    m.a0 = uint4((ev.x & 0xFFFFu) | ((od.x & 0xFFFFu) << 16u), (ev.x >> 16u) | (od.x & 0xFFFF0000u),
                 (ev.y & 0xFFFFu) | ((od.y & 0xFFFFu) << 16u), (ev.y >> 16u) | (od.y & 0xFFFF0000u));
    m.a1 = uint4((ev.z & 0xFFFFu) | ((od.z & 0xFFFFu) << 16u), (ev.z >> 16u) | (od.z & 0xFFFF0000u),
                 (ev.w & 0xFFFFu) | ((od.w & 0xFFFFu) << 16u), (ev.w >> 16u) | (od.w & 0xFFFF0000u));
    return m;
}
void LoadScratchElem(uint idx, uint gx16, uint gy16, int halfW, int halfH) {
    uint ty = idx / 18u;
    uint tx = idx - ty * 18u;
    int sx = int(gx16) + int(tx) - 1;
    int sy = int(gy16) + int(ty) - 1;
    uint4 v = uint4(0u, 0u, 0u, 0u);
    if (sx >= 0 && sx < halfW && sy >= 0 && sy < halfH) {
        v = ScratchBuffer.Load4()HLSL" << inBaseOverride << R"HLSL(u + uint(sy + 1) * )HLSL" << pl.rowStride << R"HLSL(u + uint(sx + 1) * 16u);
    }
    uint b = idx * 4u;
    sMem[b + 0u] = v.x; sMem[b + 1u] = v.y; sMem[b + 2u] = v.z; sMem[b + 3u] = v.w;
}

[WaveSize(32)]
[numthreads(256, 1, 1)]
void fsr4_model_v07_fp8_no_scale_postpass(uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex) {
)HLSL";
    if (pl.useInputExposure) {
        os << "    if ((gid.x | gid.y | gtid) == 0u) {\n"
           << "        float rawE0 = r_input_exposure.Load(int3(0, 0, 0));\n"
           << "        rw_auto_exposure_texture[uint2(1, 0)] = (rawE0 == 0.0f) ? 1.0f : rawE0;\n"
           << "    }\n";
    }
    os << R"HLSL(    const uint halfW = uint(int(width) / 2);
    const uint halfH = uint(int(height) / 2);
    const uint lane = gtid & 31u, lane16 = lane & 15u, hw = lane >> 4, peer = lane ^ 16u;
    const uint y0 = (gtid >> 5) * 2u, y1 = y0 + 1u;
    const uint hx = gid.x * 16u + lane16, hy = gid.y * 16u + y0 + hw;

    LoadScratchElem(gtid, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));
    if (gtid < 68u) LoadScratchElem(gtid + 256u, gid.x * 16u, gid.y * 16u, int(halfW), int(halfH));
    GroupMemoryBarrierWithGroupSync();

    // W1: 9 taps x 2 tiles (row y0 & row y1), ZERO shuffle (LDS broadcast to both half-waves!)
    AccF s1_0 = { B1[hw * 2u + 0u], B1[hw * 2u + 1u] }, s1_1 = s1_0;
    uint4 sk0 = uint4(0, 0, 0, 0), sk1 = uint4(0, 0, 0, 0);
    [unroll] for (uint dy = 0u; dy < 3u; ++dy) {
        [unroll] for (uint dx = 0u; dx < 3u; ++dx) {
            uint wb = ((dy * 3u + dx) * 16u + lane16) * 2u;
            MatF A = { W1[wb], W1[wb + 1u] };
            uint li0 = ((y0 + dy) * 18u + (lane16 + dx)) * 4u;
            uint li1 = ((y1 + dy) * 18u + (lane16 + dx)) * 4u;
            uint4 v0 = uint4(sMem[li0], sMem[li0 + 1u], sMem[li0 + 2u], sMem[li0 + 3u]);
            uint4 v1 = uint4(sMem[li1], sMem[li1 + 1u], sMem[li1 + 2u], sMem[li1 + 3u]);
            if (dy == 1u && dx == 1u) { sk0 = v0; sk1 = v1; }
            s1_0 = WmmaF16(A, UnpackI8ToMatF(v0), s1_0);
            s1_1 = WmmaF16(A, UnpackI8ToMatF(v1), s1_1);
        }
    }
)HLSL";
    os << "    const float invG1 = " << fLit(invG1) << ";\n";
    os << R"HLSL(    s1_0.lo *= invG1; s1_0.hi *= invG1; s1_1.lo *= invG1; s1_1.hi *= invG1;
    MatF ms0 = InterleaveAccToMatF(s1_0, peer, hw, false);
    MatF ms1 = InterleaveAccToMatF(s1_1, peer, hw, false);

    // Stream W2 -> ReLU -> W3 in two 16ch halves with skip0/skip1 + B3 fused
    AccF r0, r1;
    {
        int4 u0 = unpack_s8s32(int8_t4_packed(sk0.x)), u1 = unpack_s8s32(int8_t4_packed(sk0.y));
        int4 u2 = unpack_s8s32(int8_t4_packed(sk0.z)), u3 = unpack_s8s32(int8_t4_packed(sk0.w));
        r0.lo = (hw == 0u) ? float4(u0.x * IN_S[0].x, u0.z * IN_S[0].z, u1.x * IN_S[1].x, u1.z * IN_S[1].z) + B3[0]
                           : float4(u0.y * IN_S[0].y, u0.w * IN_S[0].w, u1.y * IN_S[1].y, u1.w * IN_S[1].w) + B3[2];
        r0.hi = (hw == 0u) ? float4(u2.x * IN_S[2].x, u2.z * IN_S[2].z, u3.x * IN_S[3].x, u3.z * IN_S[3].z) + B3[1]
                           : float4(u2.y * IN_S[2].y, u2.w * IN_S[2].w, u3.y * IN_S[3].y, u3.w * IN_S[3].w) + B3[3];
        int4 v0 = unpack_s8s32(int8_t4_packed(sk1.x)), v1 = unpack_s8s32(int8_t4_packed(sk1.y));
        int4 v2 = unpack_s8s32(int8_t4_packed(sk1.z)), v3 = unpack_s8s32(int8_t4_packed(sk1.w));
        r1.lo = (hw == 0u) ? float4(v0.x * IN_S[0].x, v0.z * IN_S[0].z, v1.x * IN_S[1].x, v1.z * IN_S[1].z) + B3[0]
                           : float4(v0.y * IN_S[0].y, v0.w * IN_S[0].w, v1.y * IN_S[1].y, v1.w * IN_S[1].w) + B3[2];
        r1.hi = (hw == 0u) ? float4(v2.x * IN_S[2].x, v2.z * IN_S[2].z, v3.x * IN_S[3].x, v3.z * IN_S[3].z) + B3[1]
                           : float4(v2.y * IN_S[2].y, v2.w * IN_S[2].w, v3.y * IN_S[3].y, v3.w * IN_S[3].w) + B3[3];
    }
    [unroll] for (uint hb = 0u; hb < 2u; ++hb) {
        uint w2b = (hb * 16u + lane16) * 2u;
        MatF AW2 = { W2[w2b], W2[w2b + 1u] };
        AccF hb0 = { B2[(hb * 2u + hw) * 2u], B2[(hb * 2u + hw) * 2u + 1u] }, hb1 = hb0;
        hb0 = WmmaF16(AW2, ms0, hb0); hb1 = WmmaF16(AW2, ms1, hb1);
        MatF mh0 = InterleaveAccToMatF(hb0, peer, hw, true);
        MatF mh1 = InterleaveAccToMatF(hb1, peer, hw, true);
        uint w3b = (hb * 16u + lane16) * 2u;
        MatF AW3 = { W3[w3b], W3[w3b + 1u] };
        r0 = WmmaF16(AW3, mh0, r0); r1 = WmmaF16(AW3, mh1, r1);
    }
    MatF mt0 = InterleaveAccToMatF(r0, peer, hw, false);
    MatF mt1 = InterleaveAccToMatF(r1, peer, hw, false);

    // W4: ob=0 (sp0+sp1), ob=1 (sp2+sp3), hw=0 owns y0 (tile0), hw=1 owns y1 (tile1)
    uint w4b0 = lane16 * 2u;
    MatF AW4_0 = { W4[w4b0], W4[w4b0 + 1u] };
    AccF o0_0 = { B4[hw * 2u], B4[hw * 2u + 1u] }, o0_1 = o0_0;
    o0_0 = WmmaF16(AW4_0, mt0, o0_0); o0_1 = WmmaF16(AW4_0, mt1, o0_1);
    float4 my0 = (hw == 0u) ? o0_0.lo : o0_1.lo, sd0 = (hw == 0u) ? o0_1.lo : o0_0.lo;
    float4 gt0 = float4(WaveReadLaneAt(sd0.x, peer), WaveReadLaneAt(sd0.y, peer), WaveReadLaneAt(sd0.z, peer), WaveReadLaneAt(sd0.w, peer));
    float4 ev0 = (hw == 0u) ? my0 : gt0, od0 = (hw == 0u) ? gt0 : my0;
    float4 my1 = (hw == 0u) ? o0_0.hi : o0_1.hi, sd1 = (hw == 0u) ? o0_1.hi : o0_0.hi;
    float4 gt1 = float4(WaveReadLaneAt(sd1.x, peer), WaveReadLaneAt(sd1.y, peer), WaveReadLaneAt(sd1.z, peer), WaveReadLaneAt(sd1.w, peer));
    float4 ev1 = (hw == 0u) ? my1 : gt1, od1 = (hw == 0u) ? gt1 : my1;

    uint w4b1 = (16u + lane16) * 2u;
    MatF AW4_1 = { W4[w4b1], W4[w4b1 + 1u] };
    AccF o1_0 = { B4[(2u + hw) * 2u], B4[(2u + hw) * 2u + 1u] }, o1_1 = o1_0;
    o1_0 = WmmaF16(AW4_1, mt0, o1_0); o1_1 = WmmaF16(AW4_1, mt1, o1_1);
    float4 my2 = (hw == 0u) ? o1_0.lo : o1_1.lo, sd2 = (hw == 0u) ? o1_1.lo : o1_0.lo;
    float4 gt2 = float4(WaveReadLaneAt(sd2.x, peer), WaveReadLaneAt(sd2.y, peer), WaveReadLaneAt(sd2.z, peer), WaveReadLaneAt(sd2.w, peer));
    float4 ev2 = (hw == 0u) ? my2 : gt2, od2 = (hw == 0u) ? gt2 : my2;
    float4 my3 = (hw == 0u) ? o1_0.hi : o1_1.hi, sd3 = (hw == 0u) ? o1_1.hi : o1_0.hi;
    float4 gt3 = float4(WaveReadLaneAt(sd3.x, peer), WaveReadLaneAt(sd3.y, peer), WaveReadLaneAt(sd3.z, peer), WaveReadLaneAt(sd3.w, peer));
    float4 ev3 = (hw == 0u) ? my3 : gt3, od3 = (hw == 0u) ? gt3 : my3;

    // Early rw_recurrent_0 write before LDS color barrier -> frees 16 VGPRs!
    if (hx < halfW && hy < halfH) {
        rw_recurrent_0[uint2((hx << 1) | 0u, (hy << 1) | 0u)] = half4(1.0f / (exp2(float4(ev0.x, od0.x, ev0.y, od0.y)) + 1.0f));
        rw_recurrent_0[uint2((hx << 1) | 1u, (hy << 1) | 0u)] = half4(1.0f / (exp2(float4(ev1.x, od1.x, ev1.y, od1.y)) + 1.0f));
        rw_recurrent_0[uint2((hx << 1) | 0u, (hy << 1) | 1u)] = half4(1.0f / (exp2(float4(ev2.x, od2.x, ev2.y, od2.y)) + 1.0f));
        rw_recurrent_0[uint2((hx << 1) | 1u, (hy << 1) | 1u)] = half4(1.0f / (exp2(float4(ev3.x, od3.x, ev3.y, od3.y)) + 1.0f));
    }
    const half4 k0 = half4(ev0.z, od0.z, ev0.w, od0.w);
    const half4 k1 = half4(ev1.z, od1.z, ev1.w, od1.w);
    const half4 k2 = half4(ev2.z, od2.z, ev2.w, od2.w);
    const half4 k3 = half4(ev3.z, od3.z, ev3.w, od3.w);

)HLSL";
    if (pl.colorSpace == 0) {
        if (pl.useInputExposure) {
            os << "    float rawExp    = r_input_exposure.Load(int3(0, 0, 0));\n"
               << "    float expGain   = ((rawExp == 0.0f) ? 1.0f : rawExp) / preExposure;\n"
               << "    float exp150    = expGain * 150.0f;\n"
               << "    float invExp150 = asfloat(0x3BDA740Eu) / expGain;\n";
        } else {
            os << "    float expGain   = r_auto_exposure_texture.Load(int3(0, 0, 0)) / preExposure;\n"
               << "    float exp150    = expGain * 150.0f;\n"
               << "    float invExp150 = asfloat(0x3BDA740Eu) / expGain;\n";
        }
    } else if (pl.colorSpace == 2 || pl.colorSpace == 3) {
        os << "    float invExp150 = asfloat(0x3BDA740Eu);\n";
    }
    os << R"HLSL(    const float K_LOG_SCALE = asfloat(0x3DA6A830u);
    const float K_GAUSS     = asfloat(0xC050FDD8u);
    const float K_INV_LOG   = asfloat(0x41449E88u);

    int ox0 = int(gid.x * 32u), oy0 = int(gid.y * 32u);
    int lrMinX = int(round((float(ox0) + 0.5f) * inv_scale.x + (jitter.x - 0.5f))) - 1;
    int lrMinY = int(round((float(oy0) + 0.5f) * inv_scale.y + (jitter.y - 0.5f))) - 1;
    int lrMaxX = int(round((float(ox0 + 31) + 0.5f) * inv_scale.x + (jitter.x - 0.5f))) + 1;
    int lrMaxY = int(round((float(oy0 + 31) + 0.5f) * inv_scale.y + (jitter.y - 0.5f))) + 1;
    int lrW = lrMaxX - lrMinX + 1, lrH = lrMaxY - lrMinY + 1, totLr = lrW * lrH;
    bool useColorLds = (lrW > 0 && lrH > 0 && totLr <= 1168);

    GroupMemoryBarrierWithGroupSync();
    if (useColorLds) {
        int maxLrX = int(width_lr) - 1, maxLrY = int(height_lr) - 1;
        for (int idx = int(gtid); idx < totLr; idx += 256) {
            int cy = idx / lrW, cx = idx - cy * lrW;
            int sx = clamp(lrMinX + cx, 0, maxLrX), sy = clamp(lrMinY + cy, 0, maxLrY);
            float3 rawC = r_input_color.Load(int3(sx, sy, 0));
)HLSL";
    if (pl.colorSpace == 1) {
        os << "            float3 tc = rawC;\n";
    } else if (pl.colorSpace == 2) {
        os << "            float3 linHi = exp2(log2(max((rawC + 0.055f) * (1.0f / 1.055f), 1e-7f)) * 2.4f);\n"
           << "            float3 linLo = rawC * (1.0f / 12.92f);\n"
           << "            float3 linC  = float3(rawC.x < 0.04045f ? linLo.x : linHi.x, rawC.y < 0.04045f ? linLo.y : linHi.y, rawC.z < 0.04045f ? linLo.z : linHi.z);\n"
           << "            float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else if (pl.colorSpace == 3) {
        os << "            float3 pqP  = exp2(log2(max(saturate(rawC), 1e-7f)) * (1.0f / 78.84375f));\n"
           << "            float3 linC = max(exp2(log2(max(max(pqP - 0.8359375f, 0.0f) / max(18.8515625f - 18.6875f * pqP, 1e-7f), 1e-7f)) * (1.0f / 0.1593017578125f)) * (10000.0f / 300.0f), 0.0f);\n"
           << "            float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else {
        os << "            float3 tc = max(log2(rawC * exp150 + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    }
    os << R"HLSL(            sMem[idx] = uint2(uint(asuint16(half(tc.x))) | (uint(asuint16(half(tc.y))) << 16u),
                              uint(asuint16(half(tc.z))));
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (hx >= halfW || hy >= halfH) return;
    int maxLrX = int(width_lr) - 1, maxLrY = int(height_lr) - 1;
    const half4 spKer[4] = { k0, k1, k2, k3 };

    if (useColorLds) {
        [unroll] for (uint sp = 0u; sp < 4u; ++sp) {
            uint ox = (hx << 1) | (sp & 1u), oy = (hy << 1) | (sp >> 1);
            float4 kp = float4(spKer[sp]);
            float rho = 1.0f - 2.0f * rcp(exp2(kp.x) + 1.0f);
            float gx  = 2.0f / (exp2(kp.y) + 1.0f);
            float gy  = 2.0f / (exp2(kp.z) + 1.0f);
            float gx2 = (gx * gx) * K_GAUSS, gy2 = (gy * gy) * K_GAUSS;
            float cxy = ((rho * 2.0f) * gx * gy) * K_GAUSS;

            float cx = (float(ox) + 0.5f) * inv_scale.x + (jitter.x - 0.5f);
            float cy = (float(oy) + 0.5f) * inv_scale.y + (jitter.y - 0.5f);
            int ix = int(round(cx)), iy = int(round(cy));
            float fx0 = (float(uint(ix - 1)) - cx) * scale.x;
            float fx1 = (float(uint(ix    )) - cx) * scale.x;
            float fx2 = (float(uint(ix + 1)) - cx) * scale.x;
            float fx0_g = fx0 * gx2, fx1_g = fx1 * gx2, fx2_g = fx2 * gx2;

            float3 sumC = float3(0.0f, 0.0f, 0.0f);
            float  sumW = 0.0f;
            int rowBase = (iy - 1 - lrMinY) * lrW + (ix - 1 - lrMinX);
            [unroll] for (int ky = -1; ky <= 1; ++ky) {
                float fy = (float(uint(iy + ky)) - cy) * scale.y;
                float fy_cxy = fy * cxy, fy2_g = (fy * fy) * gy2;
                float w0 = exp2((fy_cxy + fx0_g) * fx0 + fy2_g);
                float3 c0 = UnpackH3(sMem[rowBase]);
                float w1 = exp2((fy_cxy + fx1_g) * fx1 + fy2_g);
                float3 c1 = UnpackH3(sMem[rowBase + 1]);
                float w2 = exp2((fy_cxy + fx2_g) * fx2 + fy2_g);
                float3 c2 = UnpackH3(sMem[rowBase + 2]);
                sumC += c0 * w0 + c1 * w1 + c2 * w2;
                sumW += w0 + w1 + w2;
                rowBase += lrW;
            }
            float3 upC = sumC * (1.0f / sumW);
            float alpha = 1.0f / (exp2(kp.w) + 1.0f);
            float3 repC = float3(r_reprojected_color.Load(int3(ox, oy, 0)));
            float3 histC = repC * alpha + (1.0f - alpha) * upC;
            rw_history_color[uint2(ox, oy)] = histC;
            float3 outC = histC;
)HLSL";
    if (pl.colorSpace == 0) {
        os << "            if (rcas_enabled == 0u) outC = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n";
    } else if (pl.colorSpace == 2) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 srHi = 1.055f * exp2(log2(max(linO, 1e-7f)) * (1.0f / 2.4f)) - 0.055f;\n"
           << "                float3 srLo = linO * 12.92f;\n"
           << "                outC = float3(linO.x < 0.0031308f ? srLo.x : srHi.x, linO.y < 0.0031308f ? srLo.y : srHi.y, linO.z < 0.0031308f ? srLo.z : srHi.z);\n"
           << "            }\n";
    } else if (pl.colorSpace == 3) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 pqY  = exp2(log2(max(saturate(linO * (300.0f / 10000.0f)), 1e-7f)) * 0.1593017578125f);\n"
           << "                outC = max(exp2(log2(max((0.8359375f + 18.8515625f * pqY) / (1.0f + 18.6875f * pqY), 1e-7f)) * 78.84375f), 0.0f);\n"
           << "            }\n";
    }
    os << R"HLSL(            rw_mlsr_output_color[uint2(ox, oy)] = min(max(outC, 0.0f), 64000.0f);
        }
    } else {
        [unroll] for (uint sp = 0u; sp < 4u; ++sp) {
            uint ox = (hx << 1) | (sp & 1u), oy = (hy << 1) | (sp >> 1);
            float4 kp = float4(spKer[sp]);
            float rho = 1.0f - 2.0f * rcp(exp2(kp.x) + 1.0f);
            float gx  = 2.0f / (exp2(kp.y) + 1.0f);
            float gy  = 2.0f / (exp2(kp.z) + 1.0f);
            float gx2 = (gx * gx) * K_GAUSS, gy2 = (gy * gy) * K_GAUSS;
            float cxy = ((rho * 2.0f) * gx * gy) * K_GAUSS;

            float cx = (float(ox) + 0.5f) * inv_scale.x + (jitter.x - 0.5f);
            float cy = (float(oy) + 0.5f) * inv_scale.y + (jitter.y - 0.5f);
            int ix = int(round(cx)), iy = int(round(cy));
            float3 sumC = float3(0.0f, 0.0f, 0.0f);
            float  sumW = 0.0f;
            [loop] for (int ky = -1; ky <= 1; ++ky) {
                int sy = clamp(iy + ky, 0, maxLrY);
                float fy = (float(uint(iy + ky)) - cy) * scale.y;
                float fy_cxy = fy * cxy, fy2_g = (fy * fy) * gy2;
                [unroll] for (int kx = -1; kx <= 1; ++kx) {
                    int sx = clamp(ix + kx, 0, maxLrX);
                    float fx = (float(uint(ix + kx)) - cx) * scale.x;
                    float w = exp2((fy_cxy + fx * gx2) * fx + fy2_g);
                    float3 rawC = r_input_color.Load(int3(sx, sy, 0));
)HLSL";
    if (pl.colorSpace == 1) {
        os << "                    float3 tc = rawC;\n";
    } else if (pl.colorSpace == 2) {
        os << "                    float3 linHi = exp2(log2(max((rawC + 0.055f) * (1.0f / 1.055f), 1e-7f)) * 2.4f);\n"
           << "                    float3 linLo = rawC * (1.0f / 12.92f);\n"
           << "                    float3 linC  = float3(rawC.x < 0.04045f ? linLo.x : linHi.x, rawC.y < 0.04045f ? linLo.y : linHi.y, rawC.z < 0.04045f ? linLo.z : linHi.z);\n"
           << "                    float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else if (pl.colorSpace == 3) {
        os << "                    float3 pqP  = exp2(log2(max(saturate(rawC), 1e-7f)) * (1.0f / 78.84375f));\n"
           << "                    float3 linC = max(exp2(log2(max(max(pqP - 0.8359375f, 0.0f) / max(18.8515625f - 18.6875f * pqP, 1e-7f), 1e-7f)) * (1.0f / 0.1593017578125f)) * (10000.0f / 300.0f), 0.0f);\n"
           << "                    float3 tc = max(log2(linC * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    } else {
        os << "                    float3 tc = max(log2(rawC * exp150 + 1.0f) * K_LOG_SCALE, 0.0f);\n";
    }
    os << R"HLSL(                    sumC += tc * w; sumW += w;
                }
            }
            float3 upC = sumC * (1.0f / sumW);
            float alpha = 1.0f / (exp2(kp.w) + 1.0f);
            float3 repC = float3(r_reprojected_color.Load(int3(ox, oy, 0)));
            float3 histC = repC * alpha + (1.0f - alpha) * upC;
            rw_history_color[uint2(ox, oy)] = histC;
            float3 outC = histC;
)HLSL";
    if (pl.colorSpace == 0) {
        os << "            if (rcas_enabled == 0u) outC = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n";
    } else if (pl.colorSpace == 2) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 srHi = 1.055f * exp2(log2(max(linO, 1e-7f)) * (1.0f / 2.4f)) - 0.055f;\n"
           << "                float3 srLo = linO * 12.92f;\n"
           << "                outC = float3(linO.x < 0.0031308f ? srLo.x : srHi.x, linO.y < 0.0031308f ? srLo.y : srHi.y, linO.z < 0.0031308f ? srLo.z : srHi.z);\n"
           << "            }\n";
    } else if (pl.colorSpace == 3) {
        os << "            if (rcas_enabled == 0u) {\n"
           << "                float3 linO = max((exp2(histC * K_INV_LOG) - 1.0f) * invExp150, 0.0f);\n"
           << "                float3 pqY  = exp2(log2(max(saturate(linO * (300.0f / 10000.0f)), 1e-7f)) * 0.1593017578125f);\n"
           << "                outC = max(exp2(log2(max((0.8359375f + 18.8515625f * pqY) / (1.0f + 18.6875f * pqY), 1e-7f)) * 78.84375f), 0.0f);\n"
           << "            }\n";
    }
    os << R"HLSL(            rw_mlsr_output_color[uint2(ox, oy)] = min(max(outC, 0.0f), 64000.0f);
        }
    }
}
)HLSL";
    return writeTextFile(outPath, os.str());
}


} // namespace noexcuse
