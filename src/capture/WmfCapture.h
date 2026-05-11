#pragma once

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

#include <d3d11_1.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>

#include "capture/CapturedFrame.h"
#include "capture/FormatEnumerator.h"
#include "capture/FrameSlot.h"
#include "capture/HwMjpgDecoder.h"
#include "util/Hr.h"

namespace uvc {

class D3D11Context;

struct CaptureStats {
    std::atomic<uint64_t> framesProduced{0};
    std::atomic<uint64_t> framesDropped{0};
    std::atomic<uint64_t> readSampleErrors{0};
    std::atomic<int64_t>  lastSampleQpc{0};
    std::atomic<bool>     decoderIsHardware{false};
    std::atomic<bool>     deliveringDXGI{false};   // sample arrives as IMFDXGIBuffer
};

class WmfCapture {
public:
    WmfCapture() = default;
    ~WmfCapture() { Stop(); }
    WmfCapture(const WmfCapture&) = delete;
    WmfCapture& operator=(const WmfCapture&) = delete;

    // ctx must outlive this capture. slot is published to from capture thread.
    void Initialize(D3D11Context* ctx, FrameSlot* slot);
    void Shutdown() noexcept;

    // Start streaming. Throws on failure. Stops any previous stream first.
    void Start(IMFActivate* deviceActivate, const VideoFormat& fmt);
    void Stop() noexcept;

    bool IsRunning() const noexcept { return running_.load(std::memory_order_acquire); }

    const CaptureStats& stats() const noexcept { return stats_; }
    const VideoFormat&  currentFormat() const noexcept { return current_; }

    // Whether to manually drive a hardware MJPG decoder (e.g. Intel's
    // HW M-JPEG MFT) instead of letting WMF pick a (usually CPU) decoder.
    // Effective on next Start().
    bool useHwDecoder() const noexcept { return useHwDecoder_; }
    void setUseHwDecoder(bool v) noexcept { useHwDecoder_ = v; }
    bool hwDecoderActive() const noexcept { return hwDec_.IsOpen(); }

    // Diagnostics text (status / last error) for UI overlay; thread-safe.
    std::string LastStatus() const;

private:
    void CaptureThreadProc();
    void EnsureYuy2Pool(uint32_t w, uint32_t h);
    void EnsureNv12Pool(uint32_t w, uint32_t h);
    void PinSourceNativeType(IMFMediaSource* src, const VideoFormat& fmt);
    void ConfigureOutputType(const VideoFormat& fmt);

    void SetStatus(std::string s);

    D3D11Context* ctx_ = nullptr;
    FrameSlot*    slot_ = nullptr;

    ComPtr<IMFDXGIDeviceManager> deviceMgr_;
    UINT                         deviceMgrToken_ = 0;

    ComPtr<IMFMediaSource>  source_;
    ComPtr<IMFSourceReader> reader_;

    // For YUY2 system-memory path: pool of N packed dynamic textures.
    // Capture rotates through them so the renderer's currently-bound texture
    // is never the one being written.
    static constexpr size_t kPoolSize = 3;
    ComPtr<ID3D11Texture2D> yuy2Pool_[kPoolSize];
    uint32_t yuy2TexW_ = 0;
    uint32_t yuy2TexH_ = 0;
    size_t   yuy2Cursor_ = 0;

    // For NV12 system-memory path (when decoder is CPU-only): pool of N
    // dynamic Y (R8) + UV (R8G8) texture pairs.
    ComPtr<ID3D11Texture2D> nv12PoolY_[kPoolSize];
    ComPtr<ID3D11Texture2D> nv12PoolUV_[kPoolSize];
    uint32_t nv12TexW_ = 0;
    uint32_t nv12TexH_ = 0;
    size_t   nv12Cursor_ = 0;

    VideoFormat current_{};
    Subtype     outLayout_ = Subtype::Unknown;  // YUY2 or NV12 (the on-the-wire output)

    // Optional hardware decoder we manually drive when useHwDecoder_ is set
    // and the user picked an MJPG format. The MFT is fed compressed samples
    // from SourceReader and produces NV12 (DXGI or system memory).
    bool          useHwDecoder_ = true;
    HwMjpgDecoder hwDec_;

    std::thread       thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_{false};

    CaptureStats stats_;

    mutable std::mutex statusMu_;
    std::string        status_;
};

}  // namespace uvc
