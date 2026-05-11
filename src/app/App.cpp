#include "app/App.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>

#include <mfapi.h>
#include <objbase.h>

#include "imgui.h"
#include "ui/ImGuiBackend.h"
#include "util/Log.h"
#include "util/Stopwatch.h"

namespace uvc {

namespace {
constexpr wchar_t kClassName[] = L"uvcViewerWindowClass";
constexpr wchar_t kTitle[]     = L"uvcViewer";
}  // namespace

App::~App() { Shutdown(); }

void App::Initialize(HINSTANCE hInst, int nCmdShow) {
    hInst_ = hInst;
    UVC_LOGI("App.Initialize: begin");

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) HR(hr);
    comInited_ = SUCCEEDED(hr);
    UVC_LOGI("CoInitializeEx: hr=%s", HrToString(hr).c_str());

    HR(MFStartup(MF_VERSION, MFSTARTUP_FULL));
    mfInited_ = true;
    UVC_LOGI("MFStartup ok");

    CreateAppWindow(hInst, nCmdShow);
    UVC_LOGI("Window created hwnd=%p", (void*)hwnd_);

    ctx_.Initialize(hwnd_);
    UVC_LOGI("D3D11 init: FL=0x%04x  tearing=%s  size=%ux%u",
             (unsigned)ctx_.featureLevel(),
             ctx_.tearingSupported() ? "yes" : "no",
             ctx_.width(), ctx_.height());

    renderer_.Initialize(&ctx_);
    UVC_LOGI("Renderer init ok");

    imgui_.Initialize(hwnd_, &ctx_);
    UVC_LOGI("ImGui init ok");

    capture_.Initialize(&ctx_, &slot_);
    UVC_LOGI("Capture init ok");

    RefreshDevices();
    UVC_LOGI("App.Initialize: ready (devices=%zu)", devices_.size());

    lastFpsTickQpc_ = qpc_now();
}

void App::Shutdown() noexcept {
    capture_.Shutdown();
    imgui_.Shutdown();
    renderer_.Shutdown();
    ctx_.Shutdown();

    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    UnregisterClassW(kClassName, hInst_);

    if (mfInited_) {
        MFShutdown();
        mfInited_ = false;
    }
    if (comInited_) {
        CoUninitialize();
        comInited_ = false;
    }

    // Drain any leftover frame.
    delete slot_.take();
}

void App::CreateAppWindow(HINSTANCE hInst, int nCmdShow) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &App::StaticWndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);

    RECT rc{0, 0, 1280, 720};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    hwnd_ = CreateWindowExW(0, kClassName, kTitle, WS_OVERLAPPEDWINDOW,
                            CW_USEDEFAULT, CW_USEDEFAULT,
                            rc.right - rc.left, rc.bottom - rc.top,
                            nullptr, nullptr, hInst, this);
    if (!hwnd_) throw std::runtime_error("CreateWindowExW failed");
    ShowWindow(hwnd_, nCmdShow);
    UpdateWindow(hwnd_);
}

void App::RefreshDevices() {
    StopCapture();
    devices_.clear();
    formats_.clear();
    selectedDevice_ = -1;
    uiSub_ = uiRes_ = uiFps_ = -1;

    try {
        devices_ = DeviceEnumerator::Enumerate();
        UVC_LOGI("Enumerated %zu video capture device(s)", devices_.size());
        for (size_t i = 0; i < devices_.size(); ++i) {
            char nameUtf8[256] = {};
            WideCharToMultiByte(CP_UTF8, 0, devices_[i].friendlyName.c_str(), -1,
                                nameUtf8, sizeof(nameUtf8), nullptr, nullptr);
            UVC_LOGI("  [%zu] %s", i, nameUtf8);
        }
    } catch (const std::exception& e) {
        UVC_LOGE("Enumerate failed: %s", e.what());
    }

    if (!devices_.empty()) {
        SelectDevice(0);
    }
}

void App::SelectDevice(int idx) {
    StopCapture();
    if (idx < 0 || idx >= (int)devices_.size()) {
        selectedDevice_ = -1;
        formats_.clear();
        return;
    }
    selectedDevice_ = idx;
    formats_.clear();
    uiSub_ = uiRes_ = uiFps_ = -1;

    UVC_LOGI("SelectDevice(%d): enumerating formats...", idx);
    try {
        ComPtr<IMFMediaSource> src;
        HR(devices_[idx].activate->ActivateObject(IID_PPV_ARGS(&src)));
        formats_ = FormatEnumerator::Enumerate(src.Get());
        src->Shutdown();
        // Detach so the activate can produce a fresh source next time.
        devices_[idx].activate->DetachObject();
        UVC_LOGI("  -> %zu media types", formats_.size());
        // Log a compact summary of distinct (subtype,w,h) combos.
        int loggedCount = 0;
        for (auto& f : formats_) {
            if (loggedCount++ < 20) {
                UVC_LOGT("    %s", f.label().c_str());
            }
        }
        if ((int)formats_.size() > 20) UVC_LOGT("    ...(+%zu more)", formats_.size() - 20);
    } catch (const std::exception& e) {
        UVC_LOGE("SelectDevice: %s", e.what());
        formats_.clear();
    }

    if (!formats_.empty()) {
        uiSub_ = 0;
        uiRes_ = 0;
        uiFps_ = 0;
    }
}

void App::ApplyFormat(Subtype sub, uint32_t w, uint32_t h,
                      uint32_t fpsNum, uint32_t fpsDen) {
    if (selectedDevice_ < 0 || selectedDevice_ >= (int)devices_.size()) {
        UVC_LOGW("ApplyFormat: no device selected");
        return;
    }

    const VideoFormat* chosen = nullptr;
    for (auto& f : formats_) {
        if (f.subtype == sub && f.width == w && f.height == h &&
            f.fpsNum == fpsNum && f.fpsDen == fpsDen) {
            chosen = &f;
            break;
        }
    }
    if (!chosen) {
        UVC_LOGE("ApplyFormat: no matching format (%s %ux%u@%u/%u)",
                 SubtypeLabel(sub), w, h, fpsNum, fpsDen);
        return;
    }
    UVC_LOGI("ApplyFormat: %s", chosen->label().c_str());

    try {
        lastFrame_.reset();
        capture_.Start(devices_[selectedDevice_].activate.Get(), *chosen);
        latency_.clear();
        UVC_LOGI("Capture started");
    } catch (const std::exception& e) {
        UVC_LOGE("Capture.Start failed: %s", e.what());
    }
}

void App::StopCapture() {
    if (capture_.IsRunning()) UVC_LOGI("StopCapture");
    capture_.Stop();
    lastFrame_.reset();
    latency_.clear();
}

void App::OnResize(UINT w, UINT h) {
    if (!ctx_.device()) return;
    if (w == 0 || h == 0) return;
    ctx_.Resize(w, h);
}

void App::UpdateRenderFps() {
    ++frameCounter_;
    int64_t now = qpc_now();
    double dt = qpc_to_ms(now - lastFpsTickQpc_);
    if (dt >= 500.0) {
        renderFps_ = frameCounter_ * 1000.0 / dt;
        frameCounter_ = 0;
        lastFpsTickQpc_ = now;
    }
}

void App::Frame() {
    // 1. Wait for new-frame event + window messages. When vsync is ON, also
    //    include the swapchain waitable so the loop paces with the display.
    //    With vsync OFF + tearing we deliberately skip the waitable so the
    //    loop runs purely at capture rate (no extra display-paced wakeups
    //    that would just redraw the same frame).
    HANDLE handles[2];
    DWORD  nHandles = 0;
    if (vsync_ && ctx_.swapchainWaitable())
        handles[nHandles++] = ctx_.swapchainWaitable();
    if (slot_.newFrameEvent())
        handles[nHandles++] = slot_.newFrameEvent();
    if (nHandles > 0) {
        MsgWaitForMultipleObjectsEx(nHandles, handles, /*timeoutMs=*/250,
                                    QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }

    // 2. Pump messages non-blockingly.
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (msg.message == WM_QUIT) quit_.store(true, std::memory_order_release);
    }
    if (quit_.load(std::memory_order_acquire)) return;

    // 3. ImGui new frame + UI build (skipped entirely in min-latency mode).
    imgui_.BeginFrame();
    if (showUi_) controls_.Render(*this);

    // 4. Pull latest captured frame. Refresh the retained frame only when
    //    capture has produced something new; otherwise redraw the previous
    //    one so display-rate (>= capture-rate) does not blink to black.
    bool newFrame = false;
    if (CapturedFrame* f = slot_.take()) {
        slot_.note_consumed();
        lastFrame_.reset(f);
        newFrame = true;
    }

    // 5. Render video + ImGui to backbuffer.
    renderer_.BeginFrame();
    renderer_.DrawVideo(lastFrame_.get());
    imgui_.EndFrameAndRender();

    // 6. Present. Tearing applies only when VSync is off and DXGI supports it.
    ctx_.Present(vsync_);

    // 7. Latency measured only against fresh frames.
    if (newFrame && lastFrame_) {
        latency_.push(qpc_to_ms(qpc_now() - lastFrame_->captureQpc));
    }
    UpdateRenderFps();
}

int App::Run() {
    UVC_LOGI("Entering main loop");
    // Raise render-thread priority slightly so scheduling jitter doesn't show
    // up as p95 spikes in capture->present latency. HIGHEST (not TIME_CRITICAL)
    // because we still want the OS to schedule audio/input threads above us.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    SetThreadDescription(GetCurrentThread(), L"uvc.Render");
    while (!quit_.load(std::memory_order_acquire)) {
        try {
            Frame();
        } catch (const std::exception& e) {
            UVC_LOGE("Frame() exception: %s", e.what());
            // Try to keep running unless device-removed.
            if (!ctx_.device() || ctx_.device()->GetDeviceRemovedReason() != S_OK) {
                UVC_LOGE("Device lost; exiting main loop");
                break;
            }
        }
    }
    UVC_LOGI("Main loop exit");
    return 0;
}

LRESULT CALLBACK App::StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    App* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCT*>(lp);
        self = static_cast<App*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->WndProc(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT App::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (imgui_.initialized()) {
        LRESULT r = ImGuiBackend::WndProcHandler(hwnd, msg, wp, lp);
        // Allow ImGui to swallow mouse/keyboard while the cursor is over its window.
        ImGuiIO& io = ImGui::GetIO();
        switch (msg) {
            case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP:
            case WM_RBUTTONDOWN: case WM_RBUTTONUP:
            case WM_MBUTTONDOWN: case WM_MBUTTONUP:
            case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
                if (io.WantCaptureMouse) return r;
                break;
            case WM_KEYDOWN: case WM_KEYUP: case WM_CHAR:
            case WM_SYSKEYDOWN: case WM_SYSKEYUP:
                if (io.WantCaptureKeyboard) return r;
                break;
            default: break;
        }
    }

    switch (msg) {
        case WM_SIZE: {
            UINT w = LOWORD(lp);
            UINT h = HIWORD(lp);
            if (wp != SIZE_MINIMIZED) OnResize(w, h);
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                DestroyWindow(hwnd);
                return 0;
            }
            if (wp == VK_F1) {
                showUi_ = !showUi_;
                UVC_LOGI("UI %s", showUi_ ? "shown" : "hidden");
                return 0;
            }
            break;
        default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace uvc
