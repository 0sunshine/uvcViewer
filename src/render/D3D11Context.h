#pragma once

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include "util/Hr.h"

namespace uvc {

// Owns the D3D11 device, the flip-model swapchain, and the waitable handle
// used to throttle the render loop to one frame ahead at most.
class D3D11Context {
public:
    D3D11Context() = default;
    ~D3D11Context() { Shutdown(); }
    D3D11Context(const D3D11Context&) = delete;
    D3D11Context& operator=(const D3D11Context&) = delete;

    void Initialize(HWND hwnd);
    void Shutdown() noexcept;

    void Resize(UINT w, UINT h);

    // Block until DXGI signals the next presentable frame slot is ready.
    void WaitOnSwapchain(DWORD timeoutMs = 1000);

    // Underlying handle so callers can do a multi-handle wait (e.g. wake on
    // either swapchain readiness OR a new captured frame).
    HANDLE swapchainWaitable() const noexcept { return waitable_; }

    void Present(bool vsync);

    // Accessors -------------------------------------------------------------
    ID3D11Device*           device()   const noexcept { return device_.Get(); }
    ID3D11Device1*          device1()  const noexcept { return device1_.Get(); }
    ID3D11DeviceContext*    context()  const noexcept { return context_.Get(); }
    IDXGISwapChain2*        swap()     const noexcept { return swap_.Get(); }
    ID3D11RenderTargetView* backbufferRTV() const noexcept { return rtv_.Get(); }
    HWND hwnd() const noexcept { return hwnd_; }
    UINT width() const noexcept { return width_; }
    UINT height() const noexcept { return height_; }
    bool tearingSupported() const noexcept { return tearing_; }
    D3D_FEATURE_LEVEL featureLevel() const noexcept { return featureLevel_; }

private:
    void CreateDeviceAndSwapchain(HWND hwnd);
    void AcquireBackbuffer();
    void ReleaseBackbuffer();

    HWND hwnd_ = nullptr;
    UINT width_ = 0, height_ = 0;
    bool tearing_ = false;
    D3D_FEATURE_LEVEL featureLevel_ = D3D_FEATURE_LEVEL_11_0;

    ComPtr<ID3D11Device>          device_;
    ComPtr<ID3D11Device1>         device1_;
    ComPtr<ID3D11DeviceContext>   context_;
    ComPtr<ID3D11DeviceContext1>  context1_;
    ComPtr<IDXGISwapChain2>       swap_;
    ComPtr<ID3D11RenderTargetView> rtv_;

    HANDLE waitable_ = nullptr;
};

}  // namespace uvc
