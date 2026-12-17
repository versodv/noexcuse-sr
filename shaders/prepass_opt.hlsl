// prepass_opt.hlsl — 100% lossless weight-free RDNA 3 optimization of FSR 4.1.2 prepass
// Supports both Bucket A (-DBUCKET_1080P: <=1080p) and Bucket B (default: 1440p-4K),
// plus all FSR 4.1.2 flag permutations (-DDEPTH_INVERTED, -DDISP_RES_MV, -DJITTER_CANCEL,
// -DNO_AUTO_EXPOSURE, -DNON_LINEAR).

#ifdef BUCKET_1080P
#define STRIDE16 15392u
#define BOUT16   12537792u
#else
#define STRIDE16 30752u
#define BOUT16   49958592u
#endif

cbuffer MLSR_Optimized_Constants : register(b1)
{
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

SamplerState            g_history_sampler       : register(s0);
ByteAddressBuffer       InitializerBuffer       : register(t21);
Texture2D<half3>        r_history_color         : register(t0);
Texture2D<float2>       r_velocity              : register(t1);
Texture2D<float>        r_depth                 : register(t2);
Texture2D<float3>       r_input_color           : register(t3);
Texture2D<half4>        r_recurrent_0           : register(t4);
#ifdef NO_AUTO_EXPOSURE
Texture2D<float>        r_input_exposure        : register(t6);
#endif
#if !defined(NON_LINEAR) && !defined(COLOR_SRGB) && !defined(COLOR_PQ)
Texture2D<float>        r_auto_exposure_texture : register(t17);
#endif

RWByteAddressBuffer     ScratchBuffer           : register(u13);
RWTexture2D<half3>      rw_reprojected_color    : register(u3);

static const float K_LOG_SCALE   = asfloat(0x3DA6A830u);
static const float K_EXP_SCALE   = asfloat(0x41449E88u);
static const float K_GAUSS_C     = asfloat(0xC050FDD8u);
static const float K_LUMA_R      = asfloat(0x3E59B3D0u);
static const float K_LUMA_G      = asfloat(0x3F371759u);
static const float K_LUMA_B      = asfloat(0x3D93DD98u);
static const float K_CHROMA_B    = asfloat(0x3F09F5F5u);
static const float K_CHROMA_R    = asfloat(0x3F228F71u);
static const float K_EPS         = asfloat(0x358637BDu);

groupshared uint4 sF[4][64];
#ifdef TURBO_ODD_WARP
groupshared float2 sHalfPos[64];
#endif

float3 ToLog(float3 c, float gain150)
{
#ifdef NON_LINEAR
    return c;
#elif defined(COLOR_SRGB)
    float3 linHi = exp2(log2(max((c + 0.055f) * (1.0f / 1.055f), 1e-7f)) * 2.4f);
    float3 linLo = c * (1.0f / 12.92f);
    float3 lin   = float3(c.x < 0.04045f ? linLo.x : linHi.x,
                          c.y < 0.04045f ? linLo.y : linHi.y,
                          c.z < 0.04045f ? linLo.z : linHi.z);
    return max(log2(lin * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);
#elif defined(COLOR_PQ)
    float3 p   = exp2(log2(max(saturate(c), 1e-7f)) * (1.0f / 78.84375f));
    float3 num = max(p - 0.8359375f, 0.0f);
    float3 den = max(18.8515625f - 18.6875f * p, 1e-7f);
    float3 lin = max(exp2(log2(max(num / den, 1e-7f)) * (1.0f / 0.1593017578125f)) * (10000.0f / 300.0f), 0.0f);
    return max(log2(lin * 150.0f + 1.0f) * K_LOG_SCALE, 0.0f);
#else
    return max(log2(c * gain150 + 1.0f) * K_LOG_SCALE, 0.0f);
#endif
}

half2 UnpackHalf2(uint u)
{
    return half2(asfloat16(uint16_t(u & 0xFFFFu)), asfloat16(uint16_t(u >> 16u)));
}

uint PackHalf2(half a, half b)
{
    return uint(asuint16(a)) | (uint(asuint16(b)) << 16u);
}

[WaveSize(64)]
[numthreads(16, 16, 1)]
void fsr4_model_v07_fp8_no_scale_prepass(uint3 gid : SV_GroupID, uint3 ltid : SV_GroupThreadID, uint gtid : SV_GroupIndex)
{
    uint px = (gid.x << 4u) | ltid.x;
    uint py = (gid.y << 4u) | ltid.y;

    uint4 myFeat = uint4(0u, 0u, 0u, 0u);
#ifdef TURBO_ODD_WARP
    float2 oddHalfPos = float2(-1000.0f, -1000.0f);
    bool   oobPixel   = (reset == 0u);
#endif

    if (px < width && py < height)
    {
#if defined(NON_LINEAR) || defined(COLOR_SRGB) || defined(COLOR_PQ)
        float gain150 = 150.0f;
#elif defined(NO_AUTO_EXPOSURE)
        float rawExp  = r_input_exposure.Load(int3(0, 0, 0));
        float expVal  = (rawExp == 0.0f) ? 1.0f : rawExp;
        float expGain = expVal / preExposure;
        float gain150 = expGain * 150.0f;
#else
        float expGain = r_auto_exposure_texture.Load(int3(0, 0, 0)) / preExposure;
        float gain150 = expGain * 150.0f;
#endif

        float2 fpos     = float2(px, py);
        float2 baseOff  = inv_scale * 0.5f - 0.5f;
        float2 lrCenter = fpos * inv_scale + baseOff;
        float2 lrJit    = lrCenter + jitter;

        int2 p0    = int2(floor(lrJit));
        int2 p1    = p0 + 1;
        int2 maxLR = int2(width_lr - 1u, height_lr - 1u);
        int2 c0    = clamp(p0, int2(0, 0), maxLR);
        int2 c1    = clamp(p1, int2(0, 0), maxLR);

        float3 col00 = ToLog(r_input_color.Load(int3(c0.x, c0.y, 0)), gain150);
        float3 col10 = ToLog(r_input_color.Load(int3(c1.x, c0.y, 0)), gain150);
        float3 col01 = ToLog(r_input_color.Load(int3(c0.x, c1.y, 0)), gain150);
        float3 col11 = ToLog(r_input_color.Load(int3(c1.x, c1.y, 0)), gain150);

        float dx0 = (float(p0.x) - lrJit.x) * scale.x;
        float dx1 = (float(p1.x) - lrJit.x) * scale.x;
        float dy0 = (float(p0.y) - lrJit.y) * scale.y;
        float dy1 = (float(p1.y) - lrJit.y) * scale.y;

        float wx0 = exp2(dx0 * dx0 * K_GAUSS_C);
        float wx1 = exp2(dx1 * dx1 * K_GAUSS_C);
        float wy0 = exp2(dy0 * dy0 * K_GAUSS_C);
        float wy1 = exp2(dy1 * dy1 * K_GAUSS_C);

        float w00 = wy0 * wx0;
        float w10 = wy0 * wx1;
        float w01 = wy1 * wx0;
        float w11 = wy1 * wx1;

        float wSum      = wy0 * (wx1 + wx0) + w01 + w11;
        float wMax      = max(max(w00, w10), max(w01, w11));
        float3 curColor = (w00 * col00 + w10 * col10 + w01 * col01 + w11 * col11) / wSum;
        float  alpha    = wMax * 0.1f;

        float3 histColor = (reset != 0u) ? curColor : float3(0.0f, 0.0f, 0.0f);
        float4 rec       = float4(0.0f, 0.0f, 0.0f, 0.0f);

        if (reset == 0u)
        {
#ifdef DISP_RES_MV
            float2 mv = r_velocity.Load(int3(px, py, 0)) * mv_scale;
#else
            int cx   = int(round(lrCenter.x));
            int cy   = int(round(lrCenter.y));
            int lx_m = int(round((fpos.x - 1.0f) * inv_scale.x + baseOff.x));
            int lx_p = int(round((fpos.x + 1.0f) * inv_scale.x + baseOff.x));
            int ly_m = int(round((fpos.y - 1.0f) * inv_scale.y + baseOff.y));
            int ly_p = int(round((fpos.y + 1.0f) * inv_scale.y + baseOff.y));

            float bestD = r_depth.Load(int3(cx, cy, 0));
            int   bestX = cx;
            int   bestY = cy;
            float d;
#ifdef DEPTH_INVERTED
            d = r_depth.Load(int3(lx_m, ly_m, 0)); if (d > bestD) { bestD = d; bestX = lx_m; bestY = ly_m; }
            d = r_depth.Load(int3(lx_m, cy,   0)); if (d > bestD) { bestD = d; bestX = lx_m; bestY = cy;   }
            d = r_depth.Load(int3(lx_m, ly_p, 0)); if (d > bestD) { bestD = d; bestX = lx_m; bestY = ly_p; }
            d = r_depth.Load(int3(cx,   ly_m, 0)); if (d > bestD) { bestD = d; bestX = cx;   bestY = ly_m; }
            d = r_depth.Load(int3(cx,   ly_p, 0)); if (d > bestD) { bestD = d; bestX = cx;   bestY = ly_p; }
            d = r_depth.Load(int3(lx_p, ly_m, 0)); if (d > bestD) { bestD = d; bestX = lx_p; bestY = ly_m; }
            d = r_depth.Load(int3(lx_p, cy,   0)); if (d > bestD) { bestD = d; bestX = lx_p; bestY = cy;   }
            d = r_depth.Load(int3(lx_p, ly_p, 0)); if (d > bestD) { bestD = d; bestX = lx_p; bestY = ly_p; }
#else
            d = r_depth.Load(int3(lx_m, ly_m, 0)); if (d < bestD) { bestD = d; bestX = lx_m; bestY = ly_m; }
            d = r_depth.Load(int3(lx_m, cy,   0)); if (d < bestD) { bestD = d; bestX = lx_m; bestY = cy;   }
            d = r_depth.Load(int3(lx_m, ly_p, 0)); if (d < bestD) { bestD = d; bestX = lx_m; bestY = ly_p; }
            d = r_depth.Load(int3(cx,   ly_m, 0)); if (d < bestD) { bestD = d; bestX = cx;   bestY = ly_m; }
            d = r_depth.Load(int3(cx,   ly_p, 0)); if (d < bestD) { bestD = d; bestX = cx;   bestY = ly_p; }
            d = r_depth.Load(int3(lx_p, ly_m, 0)); if (d < bestD) { bestD = d; bestX = lx_p; bestY = ly_m; }
            d = r_depth.Load(int3(lx_p, cy,   0)); if (d < bestD) { bestD = d; bestX = lx_p; bestY = cy;   }
            d = r_depth.Load(int3(lx_p, ly_p, 0)); if (d < bestD) { bestD = d; bestX = lx_p; bestY = ly_p; }
#endif

            float2 mv = r_velocity.Load(int3(bestX, bestY, 0)) * mv_scale;
#endif
#ifdef JITTER_CANCEL
            mv -= fMotionVectorJitterCancellation;
#endif
            bool validMV = !(isnan(mv.x) || isnan(mv.y) || isinf(mv.x) || isinf(mv.y) || mv.x > 1e6f || mv.y > 1e6f);

            if (validMV)
            {
                if (abs(mv.x) <= inv_size.x * 0.03125f) mv.x = 0.0f;
                if (abs(mv.y) <= inv_size.y * 0.03125f) mv.y = 0.0f;

                float2 reprojPos = fpos + mv * float2(width, height);
                float2 uv        = (reprojPos + 0.5f) / tex_size;
#ifdef TURBO_ODD_WARP
                oddHalfPos = clamp(reprojPos * 0.5f, float2(0.0f, 0.0f), float2(float((width >> 1u) - 1u), float((height >> 1u) - 1u)));
#endif

                if (reprojPos.x >= 0.0f && reprojPos.x <= float(width - 1u) &&
                    reprojPos.y >= 0.0f && reprojPos.y <= float(height - 1u))
                {
#ifdef TURBO_ODD_WARP
                    oobPixel = false;
#endif
                    float2 samplePos = uv * tex_size;
                    float2 tc1Floor  = floor(samplePos - 0.5f);
                    float2 tc1       = tc1Floor + 0.5f;
                    float2 f         = samplePos - tc1;
                    float2 f2        = f * f;

                    float2 w0  = ((1.0f - 0.5f * f) * f - 0.5f) * f;
                    float2 w1  = (1.5f * f - 2.5f) * f2 + 1.0f;
                    float2 w2  = ((2.0f - 1.5f * f) * f + 0.5f) * f;
                    float2 w3  = (0.5f * f - 0.5f) * f2;

                    float2 w12      = w1 + w2;
                    float2 offset12 = w2 / w12;

                    float2 tc0  = (tc1Floor - 0.5f) / tex_size;
                    float2 tc3  = (tc1Floor + 2.5f) / tex_size;
                    float2 tc12 = (tc1 + offset12) / tex_size;

#ifdef PREPASS_5TAP
                    float wTop = w12.x * w0.y;
                    float wBot = w12.x * w3.y;
                    float wLft = w0.x  * w12.y;
                    float wRgt = w3.x  * w12.y;
                    float wCtr = w12.x * w12.y;
                    float invW = rcp(wCtr + wTop + wBot + wLft + wRgt);
                    histColor = (float3(r_history_color.SampleLevel(g_history_sampler, float2(tc12.x, tc12.y), 0)) * wCtr
                              +  float3(r_history_color.SampleLevel(g_history_sampler, float2(tc12.x, tc0.y),  0)) * wTop
                              +  float3(r_history_color.SampleLevel(g_history_sampler, float2(tc12.x, tc3.y),  0)) * wBot
                              +  float3(r_history_color.SampleLevel(g_history_sampler, float2(tc0.x,  tc12.y), 0)) * wLft
                              +  float3(r_history_color.SampleLevel(g_history_sampler, float2(tc3.x,  tc12.y), 0)) * wRgt) * invW;
#else
                    float3 r0 = (float3(r_history_color.SampleLevel(g_history_sampler, float2(tc12.x, tc0.y),  0)) * w12.x
                              +  float3(r_history_color.SampleLevel(g_history_sampler, float2(tc0.x,  tc0.y),  0)) * w0.x
                              +  float3(r_history_color.SampleLevel(g_history_sampler, float2(tc3.x,  tc0.y),  0)) * w3.x) * w0.y;
                    float3 r1 = (float3(r_history_color.SampleLevel(g_history_sampler, float2(tc12.x, tc12.y), 0)) * w12.x
                              +  float3(r_history_color.SampleLevel(g_history_sampler, float2(tc0.x,  tc12.y), 0)) * w0.x
                              +  float3(r_history_color.SampleLevel(g_history_sampler, float2(tc3.x,  tc12.y), 0)) * w3.x) * w12.y;
                    float3 r2 = (float3(r_history_color.SampleLevel(g_history_sampler, float2(tc12.x, tc3.y),  0)) * w12.x
                              +  float3(r_history_color.SampleLevel(g_history_sampler, float2(tc0.x,  tc3.y),  0)) * w0.x
                              +  float3(r_history_color.SampleLevel(g_history_sampler, float2(tc3.x,  tc3.y),  0)) * w3.x) * w3.y;
                    histColor = (r1 + r0) + r2;
#endif

                    rec = float4(r_recurrent_0.SampleLevel(g_history_sampler, uv, 0));
                }

                histColor = max(histColor, 0.0f);
#if !defined(NON_LINEAR) && !defined(COLOR_SRGB) && !defined(COLOR_PQ)
                float3 lin = max((exp2(histColor * K_EXP_SCALE) - 1.0f) * asfloat(0x3BDA740Eu), 0.0f);
                float prevExpGain = r_auto_exposure_texture.Load(int3(1, 0, 0)) / previous_preExposure;
                histColor = max(log2((lin / prevExpGain) * gain150 + 1.0f) * K_LOG_SCALE, 0.0f);
#endif
                histColor = histColor * (1.0f - alpha) + curColor * alpha;
            }
        }

#ifdef TURBO_ODD_WARP
        if (oobPixel) histColor = curColor;
#endif
        rw_reprojected_color[uint2(px, py)] = half3(histColor);

        float yCur  = curColor.r * K_LUMA_R + curColor.g * K_LUMA_G + curColor.b * K_LUMA_B;
        float yHist = histColor.r * K_LUMA_R + histColor.g * K_LUMA_G + histColor.b * K_LUMA_B;
        float dB    = ((curColor.b - yCur) - (histColor.b - yHist)) * K_CHROMA_B;
        float dR    = ((curColor.r - yCur) - (histColor.r - yHist)) * K_CHROMA_R;
        float cDiff = sqrt(dR * dR + K_EPS + dB * dB);

        myFeat.x = PackHalf2(half(yCur)  * half(2.0h) - half(1.0h), half(yHist) * half(2.0h) - half(1.0h));
        myFeat.y = PackHalf2(half(cDiff),                           half(rec.x) * half(2.0h) - half(1.0h));
        myFeat.z = PackHalf2(half(rec.y) * half(2.0h) - half(1.0h), half(rec.z) * half(2.0h) - half(1.0h));
        myFeat.w = PackHalf2(half(rec.w) * half(2.0h) - half(1.0h), half(0.0h));
    }

    uint qLane = (ltid.x & 1u) | ((ltid.y & 1u) << 1u);
    uint qIdx  = ((ltid.y >> 1u) << 3u) | (ltid.x >> 1u);
    sF[qLane][qIdx] = myFeat;
#ifdef TURBO_ODD_WARP
    if (qLane == 0u) sHalfPos[qIdx] = oddHalfPos;
#endif
    GroupMemoryBarrierWithGroupSync();

    if (gtid < 64u)
    {
        uint qx = gtid & 7u;
        uint qy = gtid >> 3u;
        if (((gid.x << 4u) | (qx << 1u)) >= width || ((gid.y << 4u) | (qy << 1u)) >= height)
            return;

        uint4 p00 = sF[0][gtid];
        uint4 p10 = sF[1][gtid];
        uint4 p01 = sF[2][gtid];
        uint4 p11 = sF[3][gtid];

        half2 a0 = UnpackHalf2(p00.x), a1 = UnpackHalf2(p00.y), a2 = UnpackHalf2(p00.z), a3 = UnpackHalf2(p00.w);
        half2 b0 = UnpackHalf2(p10.x), b1 = UnpackHalf2(p10.y), b2 = UnpackHalf2(p10.z), b3 = UnpackHalf2(p10.w);
        half2 c0 = UnpackHalf2(p01.x), c1 = UnpackHalf2(p01.y), c2 = UnpackHalf2(p01.z), c3 = UnpackHalf2(p01.w);
        half2 d0 = UnpackHalf2(p11.x), d1 = UnpackHalf2(p11.y), d2 = UnpackHalf2(p11.z), d3 = UnpackHalf2(p11.w);

        float4 bias0 = asfloat(InitializerBuffer.Load4(1024u));
        float4 bias1 = asfloat(InitializerBuffer.Load4(1040u));
        float4 bias2 = asfloat(InitializerBuffer.Load4(1056u));
        float4 bias3 = asfloat(InitializerBuffer.Load4(1072u));

        float acc[16];
        [unroll]
        for (uint oc = 0u; oc < 16u; ++oc)
        {
            uint4 w00 = InitializerBuffer.Load4(oc * 32u);
            uint4 w10 = InitializerBuffer.Load4(oc * 32u + 16u);
            uint4 w01 = InitializerBuffer.Load4(oc * 32u + 512u);
            uint4 w11 = InitializerBuffer.Load4(oc * 32u + 528u);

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

            uint z0 = width >> 31u;
            float sTop = asfloat(asuint(s00 + s10) | z0);
            float sBot = asfloat(asuint(s01 + s11) | z0);
            acc[oc] = asfloat(asuint(sTop + sBot) | z0);
        }

        uint4 packed;
        packed.x = pack_clamp_s8(int4(round((float4(acc[0],  acc[1],  acc[2],  acc[3])  + bias0) * 64.0f)));
        packed.y = pack_clamp_s8(int4(round((float4(acc[4],  acc[5],  acc[6],  acc[7])  + bias1) * 64.0f)));
        packed.z = pack_clamp_s8(int4(round((float4(acc[8],  acc[9],  acc[10], acc[11]) + bias2) * 64.0f)));
        packed.w = pack_clamp_s8(int4(round((float4(acc[12], acc[13], acc[14], acc[15]) + bias3) * 64.0f)));

        uint outX    = (gid.x << 3u) | qx;
        uint outY    = ((gid.y << 3u) | 1u) + qy;
        uint outAddr = outY * STRIDE16 + (outX << 4u) + 16u;
#ifdef TURBO_ODD_WARP
        ScratchBuffer.Store4(BOUT16 + outAddr, packed);
#else
        ScratchBuffer.Store4(outAddr, packed);
#endif
    }
}
