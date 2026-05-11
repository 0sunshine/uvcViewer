#pragma once

#include <array>
#include <cstdint>
#include <unordered_map>
#include <utility>

#include <d3d11_1.h>

#include "capture/CapturedFrame.h"
#include "util/Hr.h"

namespace uvc {

class D3D11Context;

enum class ColorSpace : uint8_t {
    BT601_Limited = 0,
    BT709_Limited = 1,
    BT601_Full    = 2,
    BT709_Full    = 3,
};
const char* ColorSpaceName(ColorSpace cs);

class Renderer {
public:
    Renderer() = default;
    ~Renderer() { Shutdown(); }
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    void Initialize(D3D11Context* ctx);
    void Shutdown() noexcept;

    // Bind RT, clear, draw video plane (if frame != nullptr).
    void BeginFrame();
    void DrawVideo(CapturedFrame* frame);

    void SetColorSpace(ColorSpace cs);
    ColorSpace GetColorSpace() const noexcept { return cs_; }

    // Diagnostic: when true, ignore the captured texture and draw a UV
    // gradient via a debug pixel shader. Useful to bisect rendering vs
    // capture problems.
    void SetTestPattern(bool on) { testPattern_ = on; }
    bool GetTestPattern() const noexcept { return testPattern_; }

private:
    void CreatePipeline();
    void UpdateColorCB();

    // Builds (or fetches cached) SRV pair for an NV12 texture/subresource.
    struct NvSrvPair {
        ComPtr<ID3D11ShaderResourceView> y;
        ComPtr<ID3D11ShaderResourceView> uv;
    };
    const NvSrvPair& GetOrCreateNv12Srvs(ID3D11Texture2D* tex, UINT subres);
    ID3D11ShaderResourceView* GetOrCreateYuy2Srv(ID3D11Texture2D* tex);

    D3D11Context* ctx_ = nullptr;

    ComPtr<ID3D11VertexShader>      vs_;
    ComPtr<ID3D11PixelShader>       psYuy2_;
    ComPtr<ID3D11PixelShader>       psNv12_;
    ComPtr<ID3D11PixelShader>       psTest_;
    ComPtr<ID3D11SamplerState>      samp_;
    ComPtr<ID3D11Buffer>            cbColor_;
    ComPtr<ID3D11RasterizerState>   raster_;
    ComPtr<ID3D11BlendState>        blendOpaque_;
    ComPtr<ID3D11DepthStencilState> depthOff_;

    ColorSpace cs_ = ColorSpace::BT709_Limited;
    bool       cbDirty_ = true;
    bool       testPattern_ = false;

    // NV12 SRV cache: key = (texture ptr, subresource index).
    struct NvKey {
        ID3D11Texture2D* tex;
        UINT             subres;
        bool operator==(const NvKey& o) const noexcept { return tex == o.tex && subres == o.subres; }
    };
    struct NvKeyHash {
        size_t operator()(const NvKey& k) const noexcept {
            return std::hash<void*>{}(k.tex) ^ (static_cast<size_t>(k.subres) * 1315423911u);
        }
    };
    std::unordered_map<NvKey, NvSrvPair, NvKeyHash> nvCache_;

    // YUY2 SRV cache: typically one entry (single dynamic texture).
    std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D11ShaderResourceView>> yuyCache_;

    // Per-plane SRV caches for the CPU NV12 upload path (frame->textureChroma set).
    std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D11ShaderResourceView>> planeYCache_;
    std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D11ShaderResourceView>> planeUVCache_;

    // Shadow NV12 texture used when the decoder pool's texture isn't
    // shader-readable (only D3D11_BIND_DECODER). We CopySubresourceRegion
    // each frame into this shadow which has BIND_SHADER_RESOURCE.
    ComPtr<ID3D11Texture2D> shadowNv12_;
    uint32_t shadowW_ = 0;
    uint32_t shadowH_ = 0;

    ID3D11Texture2D* EnsureShadowNv12(uint32_t w, uint32_t h);
    bool   textureIsShaderReadable_ = true;
    bool   shadowLogged_ = false;
};

}  // namespace uvc
