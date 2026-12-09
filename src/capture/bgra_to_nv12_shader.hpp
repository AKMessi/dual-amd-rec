#pragma once

#include "common/cli_options.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

namespace dualamd {

struct CursorOverlayState {
    bool visible = false;
    int32_t x = 0;
    int32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    // 0 = none, 1 = BGRA color alpha-blend, 2 = monochrome (AND in .r, XOR in .g), 3 = masked color (RGB + mask in .a)
    uint32_t shapeType = 0;
    ID3D11ShaderResourceView* srv = nullptr;
};

// On-GPU HLSL compute shader running on the capture GPU (RX 6400).
// Features:
//  - Bit-exact texel Load() when src == out (1:1 native 1080p)
//  - 16-tap Lanczos2 sharpening downscaler (default) or hardware bilinear when downscaling
//  - Optional GPU hardware mouse cursor compositing (0 CPU overhead)
//  - ITU-R BT.709 limited-range RGB -> NV12 (R8_UNORM Y + R8G8_UNORM UV)
//  - Optional 4x4 ordered Bayer sub-LSB dithering on Y to eliminate dark-scene banding
class BgraToNv12Shader {
public:
    BgraToNv12Shader() = default;

    bool Initialize(
        ID3D11Device* device,
        uint32_t srcWidth,
        uint32_t srcHeight,
        uint32_t outWidth,
        uint32_t outHeight,
        ScaleFilter filter,
        bool enableDither,
        std::string& errorOut);

    void Dispatch(
        ID3D11DeviceContext* context,
        ID3D11ShaderResourceView* srcBgraSrv,
        uint32_t srcWidth,
        uint32_t srcHeight,
        const CursorOverlayState* cursor = nullptr);

    ID3D11Texture2D* OutputYTexture() const { return yTex_.Get(); }
    ID3D11Texture2D* OutputUvTexture() const { return uvTex_.Get(); }

    uint32_t OutputWidth() const { return outWidth_; }
    uint32_t OutputHeight() const { return outHeight_; }

private:
    struct alignas(16) ParamsCB {
        uint32_t srcWidth = 0;
        uint32_t srcHeight = 0;
        uint32_t outWidth = 0;
        uint32_t outHeight = 0;

        float invOutWidth = 0.0f;
        float invOutHeight = 0.0f;
        uint32_t filterMode = 0; // 0 = exact 1:1 Load, 1 = bilinear, 2 = Lanczos2
        uint32_t ditherEnabled = 1;

        int32_t cursorX = 0;
        int32_t cursorY = 0;
        uint32_t cursorW = 0;
        uint32_t cursorH = 0;

        uint32_t cursorType = 0; // 0=off, 1=color, 2=mono, 3=masked_color
        uint32_t pad0 = 0;
        uint32_t pad1 = 0;
        uint32_t pad2 = 0;
    };

    uint32_t outWidth_ = 0;
    uint32_t outHeight_ = 0;
    ScaleFilter filter_ = ScaleFilter::Lanczos;
    bool enableDither_ = true;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> shaderExact_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> shaderScaled_;
    bool exactCompileAttempted_ = false;
    bool scaledCompileAttempted_ = false;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linearSampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> paramsCb_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> yTex_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> yUav_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> uvTex_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uvUav_;
};

} // namespace dualamd
