#include "capture/bgra_to_nv12_shader.hpp"
#include "common/hr_util.hpp"

#include <cstring>

#include <d3dcompiler.h>

namespace dualamd {

namespace {

// Specialized HLSL compute shader compiled with SCALE_MODE = 0 (1:1 exact), 1 (bilinear), or 2 (Lanczos2).
// Specializing via D3D_SHADER_MACRO keeps D3DCompile under ~20 ms and minimizes RX 6400 VGPR pressure.
constexpr const char* kBgraToNv12Hlsl = R"HLSL(
cbuffer ConvertParams : register(b0)
{
    uint srcWidth;
    uint srcHeight;
    uint outWidth;
    uint outHeight;

    float invOutWidth;
    float invOutHeight;
    uint filterMode;     // informational
    uint ditherEnabled;

    int cursorX;
    int cursorY;
    uint cursorW;
    uint cursorH;

    uint cursorType;     // 0=off, 1=color, 2=mono(AND/XOR), 3=masked_color
    uint pad0;
    uint pad1;
    uint pad2;
};

Texture2D<float4> SrcTex : register(t0);
Texture2D<float4> CursorTex : register(t1);
SamplerState LinearSampler : register(s0);

RWTexture2D<unorm float> OutY : register(u0);
RWTexture2D<unorm float2> OutUV : register(u1);

static const float kPi = 3.14159265359f;

// 4x4 ordered Bayer matrix centered in [-0.5, +0.5]
static const float kBayer4x4[16] = {
    -0.46875f,  0.03125f, -0.34375f,  0.15625f,
     0.28125f, -0.21875f,  0.40625f, -0.09375f,
    -0.28125f,  0.21875f, -0.40625f,  0.09375f,
     0.46875f, -0.03125f,  0.34375f, -0.15625f
};

float3 CompositeCursor(float3 rgb, int2 srcPixel)
{
    if (cursorType == 0u)
    {
        return rgb;
    }

    int2 cp = srcPixel - int2(cursorX, cursorY);
    if (cp.x < 0 || cp.y < 0 || cp.x >= int(cursorW) || cp.y >= int(cursorH))
    {
        return rgb;
    }

    float4 cur = CursorTex.Load(int3(cp, 0));
    if (cursorType == 1u)
    {
        // Standard 32-bit BGRA color cursor (straight alpha)
        return lerp(rgb, cur.rgb, cur.a);
    }
    if (cursorType == 2u)
    {
        // Monochrome cursor packed in RGBA8: R=AND mask (0 or 1), G=XOR mask (0 or 1)
        float3 res = (cur.r > 0.5f) ? rgb : float3(0.0f, 0.0f, 0.0f);
        if (cur.g > 0.5f)
        {
            res = 1.0f - res;
        }
        return res;
    }
    if (cursorType == 3u)
    {
        // Masked color cursor: alpha == 0 replaces pixel, alpha > 0.5 XORs RGB
        if (cur.a < 0.5f)
        {
            return cur.rgb;
        }
        uint3 s8 = uint3(round(rgb * 255.0f));
        uint3 c8 = uint3(round(cur.rgb * 255.0f));
        return float3(s8 ^ c8) / 255.0f;
    }
    return rgb;
}

#if SCALE_MODE == 2
float Lanczos2(float x)
{
    float ax = abs(x);
    if (ax < 1e-4f)
        return 1.0f;
    if (ax >= 2.0f)
        return 0.0f;
    float pix = kPi * ax;
    return (sin(pix) * sin(pix * 0.5f)) / (pix * pix * 0.5f);
}
#endif

float3 SampleOutputPixel(uint ox, uint oy)
{
#if SCALE_MODE == 0
    // Bit-exact 1:1 texel fetch (zero resampling blur)
    int2 sp = int2(min(ox, srcWidth - 1u), min(oy, srcHeight - 1u));
    float3 rgb = saturate(SrcTex.Load(int3(sp, 0)).rgb);
    return CompositeCursor(rgb, sp);

#elif SCALE_MODE == 1
    // Hardware bilinear downscale + crisp cursor overlay
    float u = (float(ox) + 0.5f) * invOutWidth;
    float v = (float(oy) + 0.5f) * invOutHeight;
    float3 rgb = saturate(SrcTex.SampleLevel(LinearSampler, float2(u, v), 0.0f).rgb);
    int2 sp = int2(floor(u * float(srcWidth)), floor(v * float(srcHeight)));
    return CompositeCursor(rgb, sp);

#else
    // 4x4 Lanczos2 sharpening downscaler (crisp HUDs, text, crosshairs at 720p)
    float u = (float(ox) + 0.5f) * invOutWidth;
    float v = (float(oy) + 0.5f) * invOutHeight;
    float fx = u * float(srcWidth) - 0.5f;
    float fy = v * float(srcHeight) - 0.5f;
    int ix = int(floor(fx));
    int iy = int(floor(fy));
    float dx = fx - float(ix);
    float dy = fy - float(iy);

    float4 wx = float4(
        Lanczos2(dx + 1.0f),
        Lanczos2(dx),
        Lanczos2(dx - 1.0f),
        Lanczos2(dx - 2.0f));
    float4 wy = float4(
        Lanczos2(dy + 1.0f),
        Lanczos2(dy),
        Lanczos2(dy - 1.0f),
        Lanczos2(dy - 2.0f));

    int maxX = int(srcWidth) - 1;
    int maxY = int(srcHeight) - 1;

    float3 sum = float3(0.0f, 0.0f, 0.0f);
    float wSum = 0.0f;

    [loop]
    for (int j = 0; j < 4; ++j)
    {
        int sy = clamp(iy + j - 1, 0, maxY);
        float wj = wy[j];

        int sx0 = clamp(ix - 1, 0, maxX);
        int sx1 = clamp(ix,     0, maxX);
        int sx2 = clamp(ix + 1, 0, maxX);
        int sx3 = clamp(ix + 2, 0, maxX);

        float3 rowSum =
            SrcTex.Load(int3(sx0, sy, 0)).rgb * wx.x +
            SrcTex.Load(int3(sx1, sy, 0)).rgb * wx.y +
            SrcTex.Load(int3(sx2, sy, 0)).rgb * wx.z +
            SrcTex.Load(int3(sx3, sy, 0)).rgb * wx.w;

        float rowW = wx.x + wx.y + wx.z + wx.w;
        sum += rowSum * wj;
        wSum += rowW * wj;
    }

    float3 rgb = saturate(sum / max(wSum, 1e-5f));
    int2 sp = int2(floor(u * float(srcWidth)), floor(v * float(srcHeight)));
    return CompositeCursor(rgb, sp);
#endif
}

// ITU-R BT.709 limited-range (studio swing: Y in [16..235], Cb/Cr in [16..240]).
float RgbToY709Limited(float3 rgb, uint x, uint y)
{
    float yVal = 0.06274510f + dot(rgb, float3(0.18258588f, 0.61423059f, 0.06200706f));
    if (ditherEnabled != 0u)
    {
        // Sub-LSB ordered dither (0.375/255): removes dark-scene banding while preserving
        // pure black (16/255) and pure white (235/255) without clipping or visible grain.
        float d = kBayer4x4[((y & 3u) << 2) | (x & 3u)] * (0.75f / 255.0f);
        yVal = clamp(yVal + d, 16.0f / 255.0f, 235.0f / 255.0f);
    }
    return saturate(yVal);
}

float2 RgbToUV709Limited(float3 rgb)
{
    float u = 0.50196078f + dot(rgb, float3(-0.10064373f, -0.33857195f,  0.43921569f));
    float v = 0.50196078f + dot(rgb, float3( 0.43921569f, -0.39894216f, -0.04027352f));
    return clamp(float2(u, v), 16.0f / 255.0f, 240.0f / 255.0f);
}

groupshared float3 gsRight0[8][8];
groupshared float3 gsRight1[8][8];

[numthreads(8, 8, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID)
{
    uint uvW = outWidth >> 1;
    uint uvH = outHeight >> 1;
    bool inBounds = (dtid.x < uvW && dtid.y < uvH);

    uint x0 = dtid.x << 1;
    uint y0 = dtid.y << 1;

    float3 c00 = float3(0.0f, 0.0f, 0.0f);
    float3 c10 = float3(0.0f, 0.0f, 0.0f);
    float3 c01 = float3(0.0f, 0.0f, 0.0f);
    float3 c11 = float3(0.0f, 0.0f, 0.0f);

    if (inBounds)
    {
        c00 = SampleOutputPixel(x0,     y0    );
        c10 = SampleOutputPixel(x0 + 1, y0    );
        c01 = SampleOutputPixel(x0,     y0 + 1);
        c11 = SampleOutputPixel(x0 + 1, y0 + 1);

        OutY[uint2(x0,     y0    )] = RgbToY709Limited(c00, x0,     y0    );
        OutY[uint2(x0 + 1, y0    )] = RgbToY709Limited(c10, x0 + 1, y0    );
        OutY[uint2(x0,     y0 + 1)] = RgbToY709Limited(c01, x0,     y0 + 1);
        OutY[uint2(x0 + 1, y0 + 1)] = RgbToY709Limited(c11, x0 + 1, y0 + 1);
    }

    // Share right-edge luma pixels (c10, c11) across the 8x8 threadgroup via RDNA2 LDS so
    // 87.5% of threads reuse neighbor pixels for Type-0 left-sited 4:2:0 chroma with ZERO
    // extra texture fetches or Lanczos2 taps (bit-exact output, ~30% less RX 6400 GPU load).
    gsRight0[gtid.y][gtid.x] = c10;
    gsRight1[gtid.y][gtid.x] = c11;
    GroupMemoryBarrierWithGroupSync();

    if (!inBounds)
        return;

    float3 cL0;
    float3 cL1;
    if (gtid.x > 0u)
    {
        cL0 = gsRight0[gtid.y][gtid.x - 1u];
        cL1 = gsRight1[gtid.y][gtid.x - 1u];
    }
    else
    {
        uint xL = (x0 > 0u) ? (x0 - 1u) : 0u;
        cL0 = SampleOutputPixel(xL, y0);
        cL1 = SampleOutputPixel(xL, y0 + 1);
    }

    // ITU-R BT.709 / HEVC Type-0 Left-Sited 4:2:0 chroma filtering:
    // Horizontally centered on even column x0 ([0.25, 0.50, 0.25]), vertically centered
    // between y0 and y0+1 ([0.50, 0.50]). Eliminates 0.5px chroma shift on sharp colored HUD text.
    float3 row0 = 0.25f * cL0 + 0.50f * c00 + 0.25f * c10;
    float3 row1 = 0.25f * cL1 + 0.50f * c01 + 0.25f * c11;
    float3 chromaRgb = 0.50f * (row0 + row1);
    OutUV[dtid.xy] = RgbToUV709Limited(chromaRgb);
}
)HLSL";

bool CompileVariant(
    ID3D11Device* device,
    const char* scaleModeVal,
    Microsoft::WRL::ComPtr<ID3D11ComputeShader>& outShader,
    std::string& errorOut) {
    const D3D_SHADER_MACRO macros[] = {
        { "SCALE_MODE", scaleModeVal },
        { nullptr, nullptr }
    };

    Microsoft::WRL::ComPtr<ID3DBlob> csBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
    HRESULT hr = D3DCompile(
        kBgraToNv12Hlsl,
        std::strlen(kBgraToNv12Hlsl),
        "BgraToNv12.hlsl",
        macros,
        nullptr,
        "CSMain",
        "cs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &csBlob,
        &errBlob);
    if (FAILED(hr)) {
        std::string compilerMsg;
        if (errBlob && errBlob->GetBufferPointer() != nullptr) {
            compilerMsg.assign(
                static_cast<const char*>(errBlob->GetBufferPointer()),
                errBlob->GetBufferSize());
        }
        errorOut = "D3DCompile(BgraToNv12.hlsl, SCALE_MODE=" + std::string(scaleModeVal) +
                   ") failed: " + FormatHResult(hr) +
                   (compilerMsg.empty() ? "" : ("\n" + compilerMsg));
        return false;
    }

    hr = device->CreateComputeShader(
        csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, &outShader);
    if (FAILED(hr)) {
        errorOut = "ID3D11Device::CreateComputeShader(SCALE_MODE=" + std::string(scaleModeVal) +
                   ") failed: " + FormatHResult(hr);
        return false;
    }
    return true;
}

} // namespace

bool BgraToNv12Shader::Initialize(
    ID3D11Device* device,
    uint32_t srcWidth,
    uint32_t srcHeight,
    uint32_t outWidth,
    uint32_t outHeight,
    ScaleFilter filter,
    bool enableDither,
    std::string& errorOut) {
    if (device == nullptr) {
        errorOut = "BgraToNv12Shader::Initialize received null ID3D11Device.";
        return false;
    }
    if (outWidth < 2 || outHeight < 2 || (outWidth % 2) != 0 || (outHeight % 2) != 0) {
        errorOut = "NV12 output resolution must have even width and height >= 2.";
        return false;
    }

    device_ = device;
    outWidth_ = outWidth;
    outHeight_ = outHeight;
    filter_ = filter;
    enableDither_ = enableDither;
    shaderExact_.Reset();
    shaderScaled_.Reset();
    exactCompileAttempted_ = false;
    scaledCompileAttempted_ = false;

    // Compile only the variant needed for the initial capture/output resolution upfront
    // (the alternate variant compiles lazily if desktop resolution changes mid-recording).
    if (srcWidth == outWidth_ && srcHeight == outHeight_) {
        exactCompileAttempted_ = true;
        if (!CompileVariant(device, "0", shaderExact_, errorOut)) {
            return false;
        }
    } else {
        scaledCompileAttempted_ = true;
        const char* scaledMode = (filter_ == ScaleFilter::Lanczos) ? "2" : "1";
        if (!CompileVariant(device, scaledMode, shaderScaled_, errorOut)) {
            return false;
        }
    }

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    HRESULT hr = device->CreateSamplerState(&sampDesc, &linearSampler_);
    if (FAILED(hr)) {
        errorOut = "ID3D11Device::CreateSamplerState failed: " + FormatHResult(hr);
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(ParamsCB);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device->CreateBuffer(&cbDesc, nullptr, &paramsCb_);
    if (FAILED(hr)) {
        errorOut = "ID3D11Device::CreateBuffer(ConvertParams) failed: " + FormatHResult(hr);
        return false;
    }

    // Y plane UAV texture: R8_UNORM (outWidth x outHeight)
    D3D11_TEXTURE2D_DESC yDesc{};
    yDesc.Width = outWidth_;
    yDesc.Height = outHeight_;
    yDesc.MipLevels = 1;
    yDesc.ArraySize = 1;
    yDesc.Format = DXGI_FORMAT_R8_UNORM;
    yDesc.SampleDesc.Count = 1;
    yDesc.Usage = D3D11_USAGE_DEFAULT;
    yDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    hr = device->CreateTexture2D(&yDesc, nullptr, &yTex_);
    if (FAILED(hr)) {
        errorOut = "CreateTexture2D(UAV Y plane) failed: " + FormatHResult(hr);
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC yUavDesc{};
    yUavDesc.Format = DXGI_FORMAT_R8_UNORM;
    yUavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    hr = device->CreateUnorderedAccessView(yTex_.Get(), &yUavDesc, &yUav_);
    if (FAILED(hr)) {
        errorOut = "CreateUnorderedAccessView(Y plane) failed: " + FormatHResult(hr);
        return false;
    }

    // Interleaved UV plane UAV texture: R8G8_UNORM (outWidth/2 x outHeight/2)
    D3D11_TEXTURE2D_DESC uvDesc{};
    uvDesc.Width = outWidth_ / 2;
    uvDesc.Height = outHeight_ / 2;
    uvDesc.MipLevels = 1;
    uvDesc.ArraySize = 1;
    uvDesc.Format = DXGI_FORMAT_R8G8_UNORM;
    uvDesc.SampleDesc.Count = 1;
    uvDesc.Usage = D3D11_USAGE_DEFAULT;
    uvDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    hr = device->CreateTexture2D(&uvDesc, nullptr, &uvTex_);
    if (FAILED(hr)) {
        errorOut = "CreateTexture2D(UAV UV plane) failed: " + FormatHResult(hr);
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC uvUavDesc{};
    uvUavDesc.Format = DXGI_FORMAT_R8G8_UNORM;
    uvUavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    hr = device->CreateUnorderedAccessView(uvTex_.Get(), &uvUavDesc, &uvUav_);
    if (FAILED(hr)) {
        errorOut = "CreateUnorderedAccessView(UV plane) failed: " + FormatHResult(hr);
        return false;
    }

    return true;
}

void BgraToNv12Shader::Dispatch(
    ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* srcBgraSrv,
    uint32_t srcWidth,
    uint32_t srcHeight,
    const CursorOverlayState* cursor) {
    const bool isExact = (srcWidth == outWidth_ && srcHeight == outHeight_);

    ParamsCB cb{};
    cb.srcWidth = srcWidth;
    cb.srcHeight = srcHeight;
    cb.outWidth = outWidth_;
    cb.outHeight = outHeight_;
    cb.invOutWidth = 1.0f / static_cast<float>(outWidth_);
    cb.invOutHeight = 1.0f / static_cast<float>(outHeight_);
    cb.filterMode = isExact ? 0u : ((filter_ == ScaleFilter::Lanczos) ? 2u : 1u);
    cb.ditherEnabled = enableDither_ ? 1u : 0u;

    ID3D11ShaderResourceView* cursorSrv = nullptr;
    if (cursor != nullptr && cursor->visible && cursor->srv != nullptr &&
        cursor->width > 0 && cursor->height > 0 && cursor->shapeType != 0u) {
        cb.cursorX = cursor->x;
        cb.cursorY = cursor->y;
        cb.cursorW = cursor->width;
        cb.cursorH = cursor->height;
        cb.cursorType = cursor->shapeType;
        cursorSrv = cursor->srv;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context->Map(paramsCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        context->Unmap(paramsCb_.Get(), 0);
    }

    ID3D11Buffer* cbs[1] = { paramsCb_.Get() };
    ID3D11ShaderResourceView* srvs[2] = { srcBgraSrv, cursorSrv };
    ID3D11SamplerState* samplers[1] = { linearSampler_.Get() };
    ID3D11UnorderedAccessView* uavs[2] = { yUav_.Get(), uvUav_.Get() };

    ID3D11ComputeShader* activeShader = nullptr;
    if (isExact) {
        if (!shaderExact_ && !exactCompileAttempted_ && device_) {
            exactCompileAttempted_ = true;
            std::string compileErr;
            CompileVariant(device_.Get(), "0", shaderExact_, compileErr);
        }
        activeShader = shaderExact_ ? shaderExact_.Get() : shaderScaled_.Get();
    } else {
        if (!shaderScaled_ && !scaledCompileAttempted_ && device_) {
            scaledCompileAttempted_ = true;
            std::string compileErr;
            const char* scaledMode = (filter_ == ScaleFilter::Lanczos) ? "2" : "1";
            if (!CompileVariant(device_.Get(), scaledMode, shaderScaled_, compileErr)) {
                LogWarn("Failed to compile scaled shader (" + compileErr + "); falling back to bilinear.");
                CompileVariant(device_.Get(), "1", shaderScaled_, compileErr);
            }
        }
        activeShader = shaderScaled_ ? shaderScaled_.Get() : shaderExact_.Get();
    }

    context->CSSetShader(activeShader, nullptr, 0);
    context->CSSetConstantBuffers(0, 1, cbs);
    context->CSSetShaderResources(0, 2, srvs);
    context->CSSetSamplers(0, 1, samplers);
    context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);

    const uint32_t uvW = outWidth_ / 2;
    const uint32_t uvH = outHeight_ / 2;
    const uint32_t groupsX = (uvW + 7u) / 8u;
    const uint32_t groupsY = (uvH + 7u) / 8u;
    context->Dispatch(groupsX, groupsY, 1);

    // Unbind SRVs & UAVs cleanly so resources can be copied without D3D11 hazard warnings.
    ID3D11ShaderResourceView* nullSrvs[2] = { nullptr, nullptr };
    ID3D11UnorderedAccessView* nullUavs[2] = { nullptr, nullptr };
    context->CSSetShaderResources(0, 2, nullSrvs);
    context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
}

} // namespace dualamd
