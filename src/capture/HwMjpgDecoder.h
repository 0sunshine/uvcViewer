#pragma once

#include <cstdint>

#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>

#include "util/Hr.h"

namespace uvc {

// Wraps a hardware MJPG → NV12 decoder MFT (e.g. Intel's M-JPEG Decoder MFT).
// We drive it manually because letting WMF's SourceReader auto-select picks
// Microsoft's CPU JPEG decoder on most machines.
//
// The MFT is configured with a DXGI device manager so output can be a D3D11
// texture (zero-copy). If the MFT refuses the manager, we fall back to
// system-memory output that the caller uploads to GPU.
class HwMjpgDecoder {
public:
    enum class EventKind { None, NeedInput, HaveOutput, FormatChange, Shutdown };

    HwMjpgDecoder() = default;
    ~HwMjpgDecoder() { Shutdown(); }
    HwMjpgDecoder(const HwMjpgDecoder&) = delete;
    HwMjpgDecoder& operator=(const HwMjpgDecoder&) = delete;

    // Searches MFTEnumEx for a HW SYNC MJPG decoder, activates it, and
    // configures input/output media types. dxgiManager may be nullptr —
    // then output goes to system memory.
    // Returns the friendly name of the activated MFT (empty on failure).
    std::string Initialize(IMFDXGIDeviceManager* dxgiManager,
                           uint32_t width, uint32_t height,
                           uint32_t fpsNum, uint32_t fpsDen);
    void Shutdown() noexcept;

    bool IsOpen() const noexcept { return mft_ != nullptr; }
    bool IsAsync() const noexcept { return isAsync_; }

    // true if the MFT's output buffer is a IMFDXGIBuffer (GPU texture).
    bool DeliversDxgi() const noexcept { return deliversDxgi_; }

    // The MFT may allocate output samples itself, or it may want us to
    // provide them. Mirrors MFT_OUTPUT_STREAM_PROVIDES_SAMPLES.
    bool MftProvidesSamples() const noexcept { return mftProvidesSamples_; }

    // For async MFTs: block until the next event, classify it. Returns
    // EventKind::None if the event is something we don't handle (caller
    // can ignore and try again). Returns Shutdown on terminal failure.
    // Only meaningful when IsAsync() is true.
    EventKind WaitNextEvent(DWORD timeoutMs = INFINITE);

    // Drive the MFT. Both work for sync and async modes; for async MFTs
    // the caller must have already pulled a corresponding NeedInput /
    // HaveOutput event via WaitNextEvent.
    HRESULT ProcessInput(IMFSample* mjpgSample);
    HRESULT ProcessOutput(ComPtr<IMFSample>& outSample);

    // After format-change events.
    HRESULT ReconfigureOutput();

    // Push a drain message so a thread blocked in WaitNextEvent wakes up
    // and the caller can check its stop flag and exit cleanly.
    void Cancel();

private:
    ComPtr<IMFTransform> mft_;
    ComPtr<IMFMediaEventGenerator> eventGen_;
    ComPtr<IMFMediaType> inputType_;
    ComPtr<IMFMediaType> outputType_;
    MFT_OUTPUT_STREAM_INFO outputInfo_{};
    bool isAsync_ = false;
    bool deliversDxgi_ = false;
    bool mftProvidesSamples_ = false;
    uint32_t width_ = 0, height_ = 0, fpsNum_ = 30, fpsDen_ = 1;
};

}  // namespace uvc
