#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <windows.h>

#include "capture/DeviceEnumerator.h"
#include "capture/FormatEnumerator.h"
#include "capture/FrameSlot.h"
#include "capture/WmfCapture.h"
#include "render/D3D11Context.h"
#include "render/Renderer.h"
#include "ui/ControlsPanel.h"
#include "ui/ImGuiBackend.h"

namespace uvc {

class App {
public:
    App() = default;
    ~App();
    App(const App&) = delete;
    App& operator=(const App&) = delete;

    void Initialize(HINSTANCE hInst, int nCmdShow);
    int  Run();
    void Shutdown() noexcept;

    // ---------- UI accessors (called from ControlsPanel on the UI thread) ----
    const std::vector<DeviceInfo>& devices() const { return devices_; }
    const std::vector<VideoFormat>& formats() const { return formats_; }

    int  selectedDeviceIndex() const { return selectedDevice_; }
    void SelectDevice(int idx);
    void RefreshDevices();

    int  uiSubtypeIndex() const { return uiSub_; }
    int  uiResIndex()     const { return uiRes_; }
    int  uiFpsIndex()     const { return uiFps_; }
    void SetUiSubtypeIndex(int i) { if (i != uiSub_) { uiSub_ = i; uiRes_ = 0; uiFps_ = 0; } }
    void SetUiResIndex(int i)     { if (i != uiRes_) { uiRes_ = i; uiFps_ = 0; } }
    void SetUiFpsIndex(int i)     { uiFps_ = i; }

    void ApplyFormat(Subtype sub, uint32_t w, uint32_t h,
                     uint32_t fpsNum, uint32_t fpsDen);
    void StopCapture();
    bool isStreaming() const { return capture_.IsRunning(); }

    bool vsync() const { return vsync_; }
    void SetVsync(bool v) { vsync_ = v; }

    bool tearingAllowed()  const { return tearing_; }
    void SetTearingAllowed(bool v) { tearing_ = v; }
    bool tearingSupported() const { return ctx_.tearingSupported(); }

    ColorSpace colorSpace() const { return renderer_.GetColorSpace(); }
    void SetColorSpace(ColorSpace cs) { renderer_.SetColorSpace(cs); }

    bool testPattern() const { return renderer_.GetTestPattern(); }
    void SetTestPattern(bool b) { renderer_.SetTestPattern(b); }

    bool useHwDecoder() const { return capture_.useHwDecoder(); }
    void SetUseHwDecoder(bool v) { capture_.setUseHwDecoder(v); }
    bool hwDecoderActive() const { return capture_.hwDecoderActive(); }

    bool showUi() const { return showUi_; }
    void SetShowUi(bool b) { showUi_ = b; }

    const CaptureStats& captureStats() const { return capture_.stats(); }
    const FrameSlot&    frameSlot()    const { return slot_; }
    const LatencyRing&  latencyRing()  const { return latency_; }
    double renderFps() const { return renderFps_; }
    uint32_t backbufferWidth()  const { return ctx_.width(); }
    uint32_t backbufferHeight() const { return ctx_.height(); }

    // Internals for WndProc.
    void OnResize(UINT w, UINT h);
    void RequestQuit() { quit_.store(true, std::memory_order_release); }

private:
    void CreateAppWindow(HINSTANCE hInst, int nCmdShow);
    void Frame();
    void UpdateRenderFps();

    static LRESULT CALLBACK StaticWndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT WndProc(HWND, UINT, WPARAM, LPARAM);

    HINSTANCE hInst_ = nullptr;
    HWND      hwnd_  = nullptr;

    D3D11Context ctx_;
    Renderer     renderer_;
    ImGuiBackend imgui_;
    FrameSlot    slot_;
    WmfCapture   capture_;
    ControlsPanel controls_;
    LatencyRing   latency_;

    std::vector<DeviceInfo> devices_;
    std::vector<VideoFormat> formats_;
    int selectedDevice_ = -1;
    int uiSub_ = -1, uiRes_ = -1, uiFps_ = -1;

    bool vsync_ = false;
    bool tearing_ = true;
    bool showUi_ = true;

    std::atomic<bool> quit_{false};

    // Most-recent captured frame, retained across render iterations so we
    // can redraw at display rate even when capture is slower.
    std::unique_ptr<CapturedFrame> lastFrame_;

    // Render FPS smoothing.
    int64_t lastFpsTickQpc_ = 0;
    uint32_t frameCounter_ = 0;
    double renderFps_ = 0.0;

    bool comInited_ = false;
    bool mfInited_ = false;
};

}  // namespace uvc
