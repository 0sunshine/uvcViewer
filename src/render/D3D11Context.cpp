#include "render/D3D11Context.h"

#include <d3d11_4.h>
#include <dxgi1_5.h>

#include "util/Log.h"

namespace uvc {

namespace {

bool QueryTearingSupport(IDXGIFactory2* factory2) {
    ComPtr<IDXGIFactory5> f5;
    if (FAILED(factory2->QueryInterface(IID_PPV_ARGS(&f5)))) return false;
    BOOL allow = FALSE;
    HRESULT hr = f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                         &allow, sizeof(allow));
    return SUCCEEDED(hr) && allow;
}

}  // namespace

void D3D11Context::Initialize(HWND hwnd) {
    hwnd_ = hwnd;
    CreateDeviceAndSwapchain(hwnd);
}

void D3D11Context::Shutdown() noexcept {
    ReleaseBackbuffer();
    if (waitable_) {
        CloseHandle(waitable_);
        waitable_ = nullptr;
    }
    swap_.Reset();
    context1_.Reset();
    context_.Reset();
    device1_.Reset();
    device_.Reset();
}

void D3D11Context::CreateDeviceAndSwapchain(HWND hwnd) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    width_  = static_cast<UINT>(rc.right  - rc.left);
    height_ = static_cast<UINT>(rc.bottom - rc.top);
    if (width_  == 0) width_  = 1;
    if (height_ == 0) height_ = 1;

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#if defined(_DEBUG)
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };

    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
        levels, _countof(levels), D3D11_SDK_VERSION,
        device_.GetAddressOf(), &featureLevel_, context_.GetAddressOf());
    if (FAILED(hr) && (flags & D3D11_CREATE_DEVICE_DEBUG)) {
        // Debug layer may not be installed; retry without it.
        flags &= ~D3D11_CREATE_DEVICE_DEBUG;
        HR(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                             levels, _countof(levels), D3D11_SDK_VERSION,
                             device_.GetAddressOf(), &featureLevel_, context_.GetAddressOf()));
    } else if (FAILED(hr)) {
        HR(hr);
    }

    HR(device_.As(&device1_));
    HR(context_.As(&context1_));

    // Allow Media Foundation's capture thread to share this device safely.
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(device_.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
        UVC_LOGI("D3D11 multithread protection: %s",
                 mt->GetMultithreadProtected() ? "ON" : "FAILED");
    } else {
        UVC_LOGE("ID3D11Multithread QueryInterface failed — "
                 "capture/render races possible!");
    }

    // Make sure CPU never gets > 1 frame ahead of GPU.
    ComPtr<IDXGIDevice1> dxgiDevice;
    HR(device_.As(&dxgiDevice));
    dxgiDevice->SetMaximumFrameLatency(1);

    ComPtr<IDXGIAdapter> adapter;
    HR(dxgiDevice->GetAdapter(&adapter));

    ComPtr<IDXGIFactory2> factory;
    HR(adapter->GetParent(IID_PPV_ARGS(&factory)));

    tearing_ = QueryTearingSupport(factory.Get());

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width  = width_;
    desc.Height = height_;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.Stereo = FALSE;
    desc.SampleDesc = {1, 0};
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_NONE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (tearing_) desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

    ComPtr<IDXGISwapChain1> swap1;
    HR(factory->CreateSwapChainForHwnd(device_.Get(), hwnd, &desc,
                                       nullptr, nullptr, swap1.GetAddressOf()));
    // Disable DXGI's Alt+Enter; we handle fullscreen ourselves.
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);

    HR(swap1.As(&swap_));
    HR(swap_->SetMaximumFrameLatency(1));
    waitable_ = swap_->GetFrameLatencyWaitableObject();

    AcquireBackbuffer();
}

void D3D11Context::AcquireBackbuffer() {
    ComPtr<ID3D11Texture2D> back;
    HR(swap_->GetBuffer(0, IID_PPV_ARGS(&back)));
    HR(device_->CreateRenderTargetView(back.Get(), nullptr, rtv_.ReleaseAndGetAddressOf()));
}

void D3D11Context::ReleaseBackbuffer() {
    if (context_) {
        ID3D11RenderTargetView* nullRTV[] = {nullptr};
        context_->OMSetRenderTargets(1, nullRTV, nullptr);
    }
    rtv_.Reset();
}

void D3D11Context::Resize(UINT w, UINT h) {
    if (w == 0 || h == 0) return;
    if (w == width_ && h == height_) return;
    width_ = w;
    height_ = h;
    ReleaseBackbuffer();
    UINT flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (tearing_) flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    HR(swap_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, flags));
    AcquireBackbuffer();
}

void D3D11Context::WaitOnSwapchain(DWORD timeoutMs) {
    if (waitable_) WaitForSingleObjectEx(waitable_, timeoutMs, TRUE);
}

void D3D11Context::Present(bool vsync) {
    UINT interval = vsync ? 1u : 0u;
    UINT flags = 0;
    if (!vsync && tearing_) flags |= DXGI_PRESENT_ALLOW_TEARING;
    HRESULT hr = swap_->Present(interval, flags);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        // The caller (App) should detect device loss via a future call and rebuild;
        // for now we just throw to surface it.
        HR(hr);
    } else if (FAILED(hr)) {
        HR(hr);
    }
}

}  // namespace uvc
