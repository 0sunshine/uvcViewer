#include "render/Renderer.h"
#include "render/D3D11Context.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cstring>
#include <string>

#include "util/Log.h"

namespace uvc {

namespace {

constexpr const char* kVS = R"(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id == 1) ? 2.0 : 0.0,
                       (id == 2) ? 2.0 : 0.0);
    o.uv  = uv;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}
)";

// YUY2 path: texture bound as DXGI_FORMAT_G8R8_G8B8_UNORM.
// Sampling returns (R, G, B, A) = (U, Y, V, 1) where Y is the appropriate
// Y0 or Y1 of the macropixel selected by the sampler.
constexpr const char* kPS_YUY2 = R"(
Texture2D<float4> tex : register(t0);
SamplerState      samp : register(s0);

cbuffer Params : register(b0) {
    float4 offsets;            // x = Y bias,  y = UV bias
    float4 scales;             // x = Y gain,  y = UV gain
    row_major float3x3 m;      // [Y Pb Pr] -> [R G B]
};

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float3 s = tex.Sample(samp, uv).rgb;
    float y = (s.g - offsets.x) * scales.x;
    float u = (s.r - offsets.y) * scales.y;
    float v = (s.b - offsets.y) * scales.y;
    float3 rgb = saturate(mul(m, float3(y, u, v)));
    return float4(rgb, 1.0);
}
)";

// Diagnostic shader: ignore textures, output a UV-coded gradient.
//   red    increases left → right
//   green  increases top  → bottom
//   blue   stays 0
// A correctly-rendered fullscreen triangle covers the full viewport with a
// smooth red→yellow gradient (top) fading to green→white (bottom).
constexpr const char* kPS_Test = R"(
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return float4(uv.x, uv.y, 0.0, 1.0);
}
)";

// NV12: t0 is the Y plane as R8_UNORM, t1 is the UV plane as R8G8_UNORM.
constexpr const char* kPS_NV12 = R"(
Texture2D<float>  texY  : register(t0);
Texture2D<float2> texUV : register(t1);
SamplerState      samp  : register(s0);

cbuffer Params : register(b0) {
    float4 offsets;
    float4 scales;
    row_major float3x3 m;
};

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float  yRaw  = texY.Sample(samp, uv);
    float2 uvRaw = texUV.Sample(samp, uv);
    float y = (yRaw       - offsets.x) * scales.x;
    float u = (uvRaw.x    - offsets.y) * scales.y;
    float v = (uvRaw.y    - offsets.y) * scales.y;
    float3 rgb = saturate(mul(m, float3(y, u, v)));
    return float4(rgb, 1.0);
}
)";

ComPtr<ID3DBlob> Compile(const char* src, const char* entry, const char* target) {
    ComPtr<ID3DBlob> blob, err;
    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
#if defined(_DEBUG)
    flags |= D3DCOMPILE_DEBUG;
#endif
    HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr,
                            entry, target, flags, 0, &blob, &err);
    if (FAILED(hr)) {
        std::string msg = "shader compile failed: ";
        if (err) msg.append(static_cast<const char*>(err->GetBufferPointer()),
                            err->GetBufferSize());
        throw std::runtime_error(msg);
    }
    return blob;
}

struct ColorCB {
    float offsets[4];
    float scales[4];
    float m[12];   // 3 rows of 4 floats (3x3 padded to float4 rows)
};
static_assert(sizeof(ColorCB) == 80, "ColorCB layout");

void FillColorCB(ColorCB& cb, ColorSpace cs) {
    const bool limited = (cs == ColorSpace::BT601_Limited || cs == ColorSpace::BT709_Limited);
    const bool bt709   = (cs == ColorSpace::BT709_Limited || cs == ColorSpace::BT709_Full);

    cb.offsets[0] = limited ? (16.0f / 255.0f) : 0.0f;
    cb.offsets[1] = 128.0f / 255.0f;
    cb.offsets[2] = 0.0f;
    cb.offsets[3] = 0.0f;

    cb.scales[0] = limited ? (255.0f / 219.0f) : 1.0f;
    cb.scales[1] = limited ? (255.0f / 224.0f) : 1.0f;
    cb.scales[2] = 0.0f;
    cb.scales[3] = 0.0f;

    // Rows of the YUV(Y, Pb, Pr) -> RGB matrix.
    float r0[3], r1[3], r2[3];
    if (bt709) {
        r0[0] = 1.0f; r0[1] =  0.0f;        r0[2] =  1.5748f;
        r1[0] = 1.0f; r1[1] = -0.18732427f; r1[2] = -0.46812427f;
        r2[0] = 1.0f; r2[1] =  1.8556f;     r2[2] =  0.0f;
    } else {
        r0[0] = 1.0f; r0[1] =  0.0f;     r0[2] =  1.402f;
        r1[0] = 1.0f; r1[1] = -0.344136f; r1[2] = -0.714136f;
        r2[0] = 1.0f; r2[1] =  1.772f;    r2[2] =  0.0f;
    }
    for (int i = 0; i < 3; ++i) {
        cb.m[0 * 4 + i] = r0[i];
        cb.m[1 * 4 + i] = r1[i];
        cb.m[2 * 4 + i] = r2[i];
    }
    cb.m[3]  = 0.0f;  // row padding
    cb.m[7]  = 0.0f;
    cb.m[11] = 0.0f;
}

}  // namespace

const char* ColorSpaceName(ColorSpace cs) {
    switch (cs) {
        case ColorSpace::BT601_Limited: return "BT.601 limited";
        case ColorSpace::BT709_Limited: return "BT.709 limited";
        case ColorSpace::BT601_Full:    return "BT.601 full";
        case ColorSpace::BT709_Full:    return "BT.709 full";
    }
    return "?";
}

void Renderer::Initialize(D3D11Context* ctx) {
    ctx_ = ctx;
    CreatePipeline();
    cbDirty_ = true;
    UVC_LOGI("Renderer: shaders compiled (vs_5_0/ps_5_0), pipeline state ready");
}

void Renderer::Shutdown() noexcept {
    nvCache_.clear();
    yuyCache_.clear();
    planeYCache_.clear();
    planeUVCache_.clear();
    shadowNv12_.Reset();
    psTest_.Reset();
    blendOpaque_.Reset();
    raster_.Reset();
    depthOff_.Reset();
    cbColor_.Reset();
    samp_.Reset();
    psNv12_.Reset();
    psYuy2_.Reset();
    vs_.Reset();
    ctx_ = nullptr;
}

void Renderer::CreatePipeline() {
    auto* dev = ctx_->device();

    auto vsBlob = Compile(kVS, "main", "vs_5_0");
    HR(dev->CreateVertexShader(vsBlob->GetBufferPointer(),
                               vsBlob->GetBufferSize(), nullptr, &vs_));

    auto psYBlob = Compile(kPS_YUY2, "main", "ps_5_0");
    HR(dev->CreatePixelShader(psYBlob->GetBufferPointer(),
                              psYBlob->GetBufferSize(), nullptr, &psYuy2_));

    auto psNBlob = Compile(kPS_NV12, "main", "ps_5_0");
    HR(dev->CreatePixelShader(psNBlob->GetBufferPointer(),
                              psNBlob->GetBufferSize(), nullptr, &psNv12_));

    auto psTBlob = Compile(kPS_Test, "main", "ps_5_0");
    HR(dev->CreatePixelShader(psTBlob->GetBufferPointer(),
                              psTBlob->GetBufferSize(), nullptr, &psTest_));

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD   = D3D11_FLOAT32_MAX;
    HR(dev->CreateSamplerState(&sd, &samp_));

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(ColorCB);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    HR(dev->CreateBuffer(&bd, nullptr, &cbColor_));

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    HR(dev->CreateRasterizerState(&rd, &raster_));

    D3D11_BLEND_DESC bld{};
    bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    HR(dev->CreateBlendState(&bld, &blendOpaque_));

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = FALSE;
    HR(dev->CreateDepthStencilState(&dsd, &depthOff_));
}

void Renderer::SetColorSpace(ColorSpace cs) {
    if (cs == cs_) return;
    cs_ = cs;
    cbDirty_ = true;
}

void Renderer::UpdateColorCB() {
    if (!cbDirty_) return;
    ColorCB cb{};
    FillColorCB(cb, cs_);
    ctx_->context()->UpdateSubresource(cbColor_.Get(), 0, nullptr, &cb, 0, 0);
    cbDirty_ = false;
}

void Renderer::BeginFrame() {
    auto* dc = ctx_->context();

    auto* rtv = ctx_->backbufferRTV();
    dc->OMSetRenderTargets(1, &rtv, nullptr);

    const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    dc->ClearRenderTargetView(rtv, clear);

    D3D11_VIEWPORT vp{};
    vp.Width  = static_cast<float>(ctx_->width());
    vp.Height = static_cast<float>(ctx_->height());
    vp.MaxDepth = 1.0f;
    dc->RSSetViewports(1, &vp);
}

void Renderer::DrawVideo(CapturedFrame* frame) {
    if (!testPattern_ && (!frame || !frame->texture)) return;

    UpdateColorCB();
    auto* dc = ctx_->context();

    // Aspect-preserving viewport: letterbox/pillarbox.
    const float bbW = static_cast<float>(ctx_->width());
    const float bbH = static_cast<float>(ctx_->height());
    const float vW  = (frame && frame->width  > 0) ? static_cast<float>(frame->width)  : bbW;
    const float vH  = (frame && frame->height > 0) ? static_cast<float>(frame->height) : bbH;
    if (bbW <= 0.0f || bbH <= 0.0f || vW <= 0.0f || vH <= 0.0f) return;

    const float bbAR = bbW / bbH;
    const float vAR  = vW  / vH;
    D3D11_VIEWPORT vp{};
    if (bbAR > vAR) {
        // Window wider than video → pillarbox.
        vp.Height = bbH;
        vp.Width  = bbH * vAR;
        vp.TopLeftX = (bbW - vp.Width) * 0.5f;
        vp.TopLeftY = 0.0f;
    } else {
        vp.Width  = bbW;
        vp.Height = bbW / vAR;
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = (bbH - vp.Height) * 0.5f;
    }
    vp.MaxDepth = 1.0f;
    dc->RSSetViewports(1, &vp);

    dc->IASetInputLayout(nullptr);
    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->VSSetShader(vs_.Get(), nullptr, 0);
    dc->RSSetState(raster_.Get());
    dc->OMSetBlendState(blendOpaque_.Get(), nullptr, 0xFFFFFFFF);
    dc->OMSetDepthStencilState(depthOff_.Get(), 0);

    ID3D11SamplerState* samps[] = { samp_.Get() };
    dc->PSSetSamplers(0, 1, samps);

    ID3D11Buffer* cbs[] = { cbColor_.Get() };
    dc->PSSetConstantBuffers(0, 1, cbs);

    if (testPattern_) {
        // Bypass texture sampling: prove the rasterizer + swap chain path.
        ID3D11ShaderResourceView* nulls[2] = { nullptr, nullptr };
        dc->PSSetShaderResources(0, 2, nulls);
        dc->PSSetShader(psTest_.Get(), nullptr, 0);
    } else if (frame->layout == FrameLayout::YUY2) {
        auto* srv = GetOrCreateYuy2Srv(frame->texture.Get());
        ID3D11ShaderResourceView* views[] = { srv };
        dc->PSSetShaderResources(0, 1, views);
        dc->PSSetShader(psYuy2_.Get(), nullptr, 0);
    } else if (frame->textureChroma) {
        // Separate-plane NV12 (CPU upload from a non-D3D11-aware decoder).
        auto getSrv = [&](auto& cache, ID3D11Texture2D* t, DXGI_FORMAT fmt)
                          -> ID3D11ShaderResourceView* {
            auto it = cache.find(t);
            if (it != cache.end()) return it->second.Get();
            D3D11_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = fmt;
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipLevels = 1;
            ComPtr<ID3D11ShaderResourceView> srv;
            HR(ctx_->device()->CreateShaderResourceView(t, &d, &srv));
            auto [ins, _] = cache.emplace(t, std::move(srv));
            return ins->second.Get();
        };
        auto* ySrv  = getSrv(planeYCache_,  frame->texture.Get(),       DXGI_FORMAT_R8_UNORM);
        auto* uvSrv = getSrv(planeUVCache_, frame->textureChroma.Get(), DXGI_FORMAT_R8G8_UNORM);
        ID3D11ShaderResourceView* views[] = { ySrv, uvSrv };
        dc->PSSetShaderResources(0, 2, views);
        dc->PSSetShader(psNv12_.Get(), nullptr, 0);
    } else {
        ID3D11Texture2D* srcTex = frame->texture.Get();
        UINT subres = frame->subresourceIndex;

        // If the MF-supplied texture isn't shader-readable (decoder-only), copy
        // the specific subresource into our shadow texture, then SRV the shadow.
        D3D11_TEXTURE2D_DESC td{};
        srcTex->GetDesc(&td);
        if (!(td.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
            if (!shadowLogged_) {
                UVC_LOGW("Decoder texture lacks BIND_SHADER_RESOURCE "
                         "(bind=0x%x); using shadow copy", td.BindFlags);
                shadowLogged_ = true;
            }
            ID3D11Texture2D* shadow = EnsureShadowNv12(frame->width, frame->height);
            // Copy the matching array slice of source into our shadow's slice 0.
            D3D11_BOX box{};
            box.left = 0; box.top = 0; box.front = 0;
            box.right = frame->width;
            box.bottom = frame->height;
            box.back = 1;
            dc->CopySubresourceRegion(shadow, 0, 0, 0, 0, srcTex, subres, &box);
            srcTex = shadow;
            subres = 0;
        }

        const auto& pair = GetOrCreateNv12Srvs(srcTex, subres);
        ID3D11ShaderResourceView* views[] = { pair.y.Get(), pair.uv.Get() };
        dc->PSSetShaderResources(0, 2, views);
        dc->PSSetShader(psNv12_.Get(), nullptr, 0);
    }

    dc->Draw(3, 0);

    // Unbind SRVs so MF can re-use the texture freely next time.
    ID3D11ShaderResourceView* nulls[2] = { nullptr, nullptr };
    dc->PSSetShaderResources(0, 2, nulls);

    // Restore fullscreen viewport for ImGui.
    D3D11_VIEWPORT full{};
    full.Width  = bbW;
    full.Height = bbH;
    full.MaxDepth = 1.0f;
    dc->RSSetViewports(1, &full);
}

ID3D11ShaderResourceView* Renderer::GetOrCreateYuy2Srv(ID3D11Texture2D* tex) {
    auto it = yuyCache_.find(tex);
    if (it != yuyCache_.end()) return it->second.Get();

    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_G8R8_G8B8_UNORM;
    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    d.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    HR(ctx_->device()->CreateShaderResourceView(tex, &d, &srv));
    auto [ins, _] = yuyCache_.emplace(tex, std::move(srv));
    return ins->second.Get();
}

ID3D11Texture2D* Renderer::EnsureShadowNv12(uint32_t w, uint32_t h) {
    if (shadowNv12_ && shadowW_ == w && shadowH_ == h) return shadowNv12_.Get();
    shadowNv12_.Reset();
    // Drop any cached SRVs for the old shadow.
    nvCache_.clear();

    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_NV12;
    d.SampleDesc = {1, 0};
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    HR(ctx_->device()->CreateTexture2D(&d, nullptr, &shadowNv12_));
    shadowW_ = w;
    shadowH_ = h;
    UVC_LOGI("Renderer: shadow NV12 texture %ux%u allocated", w, h);
    return shadowNv12_.Get();
}

const Renderer::NvSrvPair& Renderer::GetOrCreateNv12Srvs(ID3D11Texture2D* tex, UINT subres) {
    NvKey key{tex, subres};
    auto it = nvCache_.find(key);
    if (it != nvCache_.end()) return it->second;

    // Determine if the resource is a Texture2DArray (MF DXVA decoders typically use arrays).
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    const bool isArray = (td.ArraySize > 1);

    NvSrvPair pair;

    auto fillDesc = [&](DXGI_FORMAT fmt, D3D11_SHADER_RESOURCE_VIEW_DESC& d) {
        d = {};
        d.Format = fmt;
        if (isArray) {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray.MostDetailedMip = 0;
            d.Texture2DArray.MipLevels = 1;
            d.Texture2DArray.FirstArraySlice = subres;
            d.Texture2DArray.ArraySize = 1;
        } else {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            d.Texture2D.MostDetailedMip = 0;
            d.Texture2D.MipLevels = 1;
        }
    };

    D3D11_SHADER_RESOURCE_VIEW_DESC dy;
    fillDesc(DXGI_FORMAT_R8_UNORM, dy);
    HRESULT hr = ctx_->device()->CreateShaderResourceView(tex, &dy, &pair.y);
    if (FAILED(hr)) {
        UVC_LOGE("CreateShaderResourceView(NV12 Y) failed: %s  "
                 "texBind=0x%x  isArray=%d  subres=%u",
                 HrToString(hr).c_str(), td.BindFlags, (int)isArray, subres);
        HR(hr);
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC duv;
    fillDesc(DXGI_FORMAT_R8G8_UNORM, duv);
    hr = ctx_->device()->CreateShaderResourceView(tex, &duv, &pair.uv);
    if (FAILED(hr)) {
        UVC_LOGE("CreateShaderResourceView(NV12 UV) failed: %s", HrToString(hr).c_str());
        HR(hr);
    }

    // Cap cache size to avoid unbounded growth if MF rotates many textures.
    if (nvCache_.size() > 32) nvCache_.clear();

    auto [ins, _] = nvCache_.emplace(key, std::move(pair));
    return ins->second;
}

}  // namespace uvc
