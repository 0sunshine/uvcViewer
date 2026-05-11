#pragma once

#include <windows.h>

namespace uvc {

class D3D11Context;

class ImGuiBackend {
public:
    void Initialize(HWND hwnd, D3D11Context* ctx);
    void Shutdown() noexcept;

    void BeginFrame();
    void EndFrameAndRender();

    // Forward Win32 messages so ImGui can capture keyboard/mouse.
    // Returns true if the message was handled by ImGui and the app should swallow it.
    static LRESULT WndProcHandler(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool initialized() const { return initialized_; }

private:
    bool initialized_ = false;
};

}  // namespace uvc
