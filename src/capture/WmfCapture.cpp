#include "capture/WmfCapture.h"

#include <cstring>
#include <optional>

#include <mferror.h>
#include <mfreadwrite.h>

#include "render/D3D11Context.h"
#include "util/Log.h"
#include "util/Mmcss.h"
#include "util/Stopwatch.h"

namespace uvc {

namespace {

constexpr DWORD kStreamIdx = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;

bool IsHardwareDecoder(IMFSourceReader* reader) {
    // Ask the reader for the decoder service via the current service interface.
    // If the negotiated path includes an MFT, MF_SOURCE_READER_MEDIASOURCE service
    // exposes IMFTransform; HW MFTs report MFT_ENUM_FLAG_HARDWARE in their attributes.
    ComPtr<IMFTransform> mft;
    HRESULT hr = reader->GetServiceForStream(
        kStreamIdx, GUID_NULL, IID_PPV_ARGS(&mft));
    if (FAILED(hr) || !mft) return false;
    ComPtr<IMFAttributes> attrs;
    if (FAILED(mft->GetAttributes(&attrs)) || !attrs) return false;
    UINT32 d3dAware = 0;
    attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3dAware);
    return d3dAware != 0;
}

// Diagnostic: list every registered MJPG -> NV12 decoder MFT, separated by
// hardware/software and sync/async. Used at startup to figure out whether
// a hardware path is feasible on this machine.
void LogAvailableMjpgDecoders() {
    MFT_REGISTER_TYPE_INFO inT  = { MFMediaType_Video, MFVideoFormat_MJPG };
    MFT_REGISTER_TYPE_INFO outT = { MFMediaType_Video, MFVideoFormat_NV12 };

    struct Query { UINT32 flags; const char* label; };
    const Query queries[] = {
        { MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SYNCMFT  | MFT_ENUM_FLAG_SORTANDFILTER, "HW SYNC" },
        { MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, "HW ASYNC" },
        { MFT_ENUM_FLAG_SYNCMFT  | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER, "SW SYNC (local)" },
    };

    UVC_LOGI("Available MJPG→NV12 decoder MFTs:");
    for (auto& q : queries) {
        IMFActivate** mfts = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, q.flags,
                               &inT, &outT, &mfts, &count);
        if (FAILED(hr)) {
            UVC_LOGW("  %s: MFTEnumEx failed %s", q.label,
                     HrToString(hr).c_str());
            continue;
        }
        UVC_LOGI("  %s: %u entr%s", q.label, count, count == 1 ? "y" : "ies");
        for (UINT32 i = 0; i < count; ++i) {
            WCHAR* name = nullptr;
            UINT32 nameLen = 0;
            char nameUtf8[256] = {};
            if (SUCCEEDED(mfts[i]->GetAllocatedString(
                    MFT_FRIENDLY_NAME_Attribute, &name, &nameLen))) {
                WideCharToMultiByte(CP_UTF8, 0, name, -1, nameUtf8,
                                    sizeof(nameUtf8), nullptr, nullptr);
                CoTaskMemFree(name);
            }
            UINT32 d3d11Aware = 0;
            mfts[i]->GetUINT32(MF_SA_D3D11_AWARE, &d3d11Aware);
            UVC_LOGI("    [%u] %s  d3d11Aware=%u",
                     i, nameUtf8[0] ? nameUtf8 : "(unnamed)", d3d11Aware);
            mfts[i]->Release();
        }
        if (mfts) CoTaskMemFree(mfts);
    }
}

}  // namespace

void WmfCapture::Initialize(D3D11Context* ctx, FrameSlot* slot) {
    ctx_ = ctx;
    slot_ = slot;

    HR(MFCreateDXGIDeviceManager(&deviceMgrToken_, &deviceMgr_));
    HR(deviceMgr_->ResetDevice(ctx_->device(), deviceMgrToken_));

    LogAvailableMjpgDecoders();
    SetStatus("Initialized");
}

void WmfCapture::Shutdown() noexcept {
    Stop();
    for (auto& t : yuy2Pool_)  t.Reset();
    for (auto& t : nv12PoolY_) t.Reset();
    for (auto& t : nv12PoolUV_) t.Reset();
    deviceMgr_.Reset();
}

void WmfCapture::Stop() noexcept {
    if (!running_.load(std::memory_order_acquire) && !thread_.joinable()) return;

    stop_.store(true, std::memory_order_release);

    // Unblock the capture thread regardless of where it is parked:
    //   - Reader->Flush cancels any in-flight ReadSample.
    //   - Source->Shutdown causes subsequent reads to fail.
    //   - HwDec.Cancel pushes drain so an async MFT's GetEvent wakes up.
    if (reader_) reader_->Flush(kStreamIdx);
    if (source_) source_->Shutdown();
    hwDec_.Cancel();

    if (thread_.joinable()) thread_.join();

    hwDec_.Shutdown();
    reader_.Reset();
    source_.Reset();

    running_.store(false, std::memory_order_release);
    stop_.store(false, std::memory_order_release);

    // Drain any pending frame in the slot.
    if (slot_) delete slot_->take();
}

void WmfCapture::PinSourceNativeType(IMFMediaSource* src, const VideoFormat& fmt) {
    ComPtr<IMFPresentationDescriptor> pd;
    HR(src->CreatePresentationDescriptor(&pd));

    BOOL selected = FALSE;
    ComPtr<IMFStreamDescriptor> sd;
    HR(pd->GetStreamDescriptorByIndex(0, &selected, &sd));

    if (!selected) {
        HR(pd->SelectStream(0));
    }

    ComPtr<IMFMediaTypeHandler> mh;
    HR(sd->GetMediaTypeHandler(&mh));

    ComPtr<IMFMediaType> chosen;
    HR(mh->GetMediaTypeByIndex(fmt.typeIndex, &chosen));
    HR(mh->SetCurrentMediaType(chosen.Get()));
}

void WmfCapture::ConfigureOutputType(const VideoFormat& fmt) {
    ComPtr<IMFMediaType> out;
    HR(MFCreateMediaType(&out));
    HR(out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));

    // For MJPG capture we ask the reader to decode to NV12. For YUY2 we
    // pass through. The "OTHER" branch is best-effort: try the native subtype.
    GUID outSubtype = fmt.subtypeGuid;
    if (fmt.subtype == Subtype::MJPG) {
        outSubtype = MFVideoFormat_NV12;
        outLayout_ = Subtype::NV12;
    } else if (fmt.subtype == Subtype::YUY2) {
        outSubtype = MFVideoFormat_YUY2;
        outLayout_ = Subtype::YUY2;
    } else if (fmt.subtype == Subtype::NV12) {
        outSubtype = MFVideoFormat_NV12;
        outLayout_ = Subtype::NV12;
    } else {
        // Try NV12 as a generic decoded target.
        outSubtype = MFVideoFormat_NV12;
        outLayout_ = Subtype::NV12;
    }
    HR(out->SetGUID(MF_MT_SUBTYPE, outSubtype));
    HR(MFSetAttributeSize(out.Get(), MF_MT_FRAME_SIZE, fmt.width, fmt.height));
    HR(MFSetAttributeRatio(out.Get(), MF_MT_FRAME_RATE, fmt.fpsNum, fmt.fpsDen));
    HR(out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    HR(out->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));

    HRESULT hr = reader_->SetCurrentMediaType(kStreamIdx, nullptr, out.Get());
    if (FAILED(hr)) {
        // Surface the error: without a CPU JPEG fallback we cannot render
        // an undecoded MJPG passthrough stream.
        HR(hr);
    }
}

void WmfCapture::EnsureNv12Pool(uint32_t w, uint32_t h) {
    if (nv12PoolY_[0] && nv12PoolUV_[0] && nv12TexW_ == w && nv12TexH_ == h) return;
    for (auto& t : nv12PoolY_)  t.Reset();
    for (auto& t : nv12PoolUV_) t.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.SampleDesc = {1, 0};
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    for (size_t i = 0; i < kPoolSize; ++i) {
        td.Width  = w;
        td.Height = h;
        td.Format = DXGI_FORMAT_R8_UNORM;
        HR(ctx_->device()->CreateTexture2D(&td, nullptr, &nv12PoolY_[i]));

        td.Width  = w / 2;
        td.Height = h / 2;
        td.Format = DXGI_FORMAT_R8G8_UNORM;
        HR(ctx_->device()->CreateTexture2D(&td, nullptr, &nv12PoolUV_[i]));
    }

    nv12TexW_ = w;
    nv12TexH_ = h;
    nv12Cursor_ = 0;
    UVC_LOGI("NV12 CPU upload pool: %zu × (Y=%ux%u R8 + UV=%ux%u R8G8)",
             kPoolSize, w, h, w / 2, h / 2);
}

void WmfCapture::EnsureYuy2Pool(uint32_t w, uint32_t h) {
    if (yuy2Pool_[0] && yuy2TexW_ == w && yuy2TexH_ == h) return;
    for (auto& t : yuy2Pool_) t.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    // G8R8_G8B8_UNORM packs YUY2; texture width = pixel width, internally
    // each 32-bit block covers 2 pixels. Width must be even.
    td.Format = DXGI_FORMAT_G8R8_G8B8_UNORM;
    td.SampleDesc = {1, 0};
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    for (auto& t : yuy2Pool_) {
        HR(ctx_->device()->CreateTexture2D(&td, nullptr, &t));
    }
    yuy2TexW_ = w;
    yuy2TexH_ = h;
    yuy2Cursor_ = 0;
    UVC_LOGI("YUY2 CPU upload pool: %zu × (%ux%u G8R8_G8B8_UNORM DYNAMIC)",
             kPoolSize, w, h);
}

void WmfCapture::Start(IMFActivate* deviceActivate, const VideoFormat& fmt) {
    Stop();

    if (!deviceActivate) throw std::runtime_error("WmfCapture::Start: device==null");
    if (fmt.width == 0 || fmt.height == 0)
        throw std::runtime_error("WmfCapture::Start: invalid format");

    UVC_LOGI("WmfCapture::Start  fmt=%s  typeIndex=%u",
             fmt.label().c_str(), fmt.typeIndex);

    // 1. Activate the media source from the device.
    ComPtr<IMFMediaSource> src;
    HRESULT hr = deviceActivate->ActivateObject(IID_PPV_ARGS(&src));
    if (FAILED(hr)) {
        UVC_LOGE("ActivateObject failed: %s", HrToString(hr).c_str());
        HR(hr);
    }
    UVC_LOGI("  Source activated");

    // 2. Build SourceReader attributes. Minimal config: just MF_LOW_LATENCY.
    //    DXGI manager and video processing flags are deliberately omitted —
    //    they trigger ERROR_BAD_LENGTH (0x80070018) on this driver.
    ComPtr<IMFAttributes> attrs;
    HR(MFCreateAttributes(&attrs, 1));
    HR(attrs->SetUINT32(MF_LOW_LATENCY, TRUE));

    ComPtr<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromMediaSource(src.Get(), attrs.Get(), &reader);
    if (FAILED(hr)) {
        UVC_LOGE("  MFCreateSourceReaderFromMediaSource failed: %s",
                 HrToString(hr).c_str());
        HR(hr);
    }
    UVC_LOGI("  SourceReader created");

    source_ = std::move(src);
    reader_ = std::move(reader);
    current_ = fmt;

    // 3. Build a minimal output media type from scratch — no copying of
    //    attributes from the camera's native type. Extra attributes like
    //    MF_MT_FRAME_SIZE_RANGE_MIN/MAX, MF_SD_VIDEO_SPHERICAL, vendor blobs,
    //    or MF_MT_DEFAULT_STRIDE with the wrong value can make ReadSample
    //    return ERROR_BAD_LENGTH downstream.
    auto makeMediaType = [&](const GUID& subtype) -> ComPtr<IMFMediaType> {
        ComPtr<IMFMediaType> t;
        HR(MFCreateMediaType(&t));
        HR(t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        HR(t->SetGUID(MF_MT_SUBTYPE, subtype));
        HR(MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, fmt.width, fmt.height));
        HR(MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, fmt.fpsNum, fmt.fpsDen));
        HR(t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
        return t;
    };

    auto setOutput = [&](const GUID& subtype, const char* label) {
        auto t = makeMediaType(subtype);
        HRESULT shr = reader_->SetCurrentMediaType(kStreamIdx, nullptr, t.Get());
        if (FAILED(shr)) {
            UVC_LOGE("  SetCurrentMediaType(%s) failed: %s",
                     label, HrToString(shr).c_str());
            HR(shr);
        }
        UVC_LOGI("  SetCurrentMediaType(%s) ok", label);
    };

    if (fmt.subtype == Subtype::MJPG) {
        if (useHwDecoder_) {
            // Manual HW path: keep SourceReader output as compressed MJPG and
            // decode through our own HwMjpgDecoder MFT (likely Intel's HW
            // M-JPEG decoder). On success the decoder produces NV12.
            setOutput(MFVideoFormat_MJPG, "MJPG passthrough (HW decode)");
            std::string mftName = hwDec_.Initialize(
                deviceMgr_.Get(), fmt.width, fmt.height,
                fmt.fpsNum, fmt.fpsDen);
            if (!mftName.empty()) {
                outLayout_ = Subtype::NV12;
                UVC_LOGI("  HW decoder online: %s  dxgiOutput=%s",
                         mftName.c_str(),
                         hwDec_.DeliversDxgi() ? "yes (intent)" : "system memory");
            } else {
                UVC_LOGW("  HW decoder unavailable — falling back to SW decode");
                hwDec_.Shutdown();
                // Two-step: re-pin native + request NV12 decoded output.
                setOutput(MFVideoFormat_NV12, "NV12 (SW decoded)");
                outLayout_ = Subtype::NV12;
            }
        } else {
            // First pin native by asking for MJPG passthrough...
            setOutput(MFVideoFormat_MJPG, "MJPG passthrough");
            // ...then request NV12 — reader keeps source on MJPG and inserts decoder.
            setOutput(MFVideoFormat_NV12, "NV12 (SW decoded)");
            outLayout_ = Subtype::NV12;
        }
    } else if (fmt.subtype == Subtype::YUY2) {
        setOutput(MFVideoFormat_YUY2, "YUY2 passthrough");
        outLayout_ = Subtype::YUY2;
    } else if (fmt.subtype == Subtype::NV12) {
        setOutput(MFVideoFormat_NV12, "NV12 passthrough");
        outLayout_ = Subtype::NV12;
    } else {
        setOutput(fmt.subtypeGuid, "user subtype");
        outLayout_ = fmt.subtype;
    }

    // 5. Re-read the actual current output type to confirm what we'll receive.
    {
        ComPtr<IMFMediaType> cur;
        if (SUCCEEDED(reader_->GetCurrentMediaType(kStreamIdx, &cur))) {
            GUID g{};
            cur->GetGUID(MF_MT_SUBTYPE, &g);
            UINT32 w = 0, h = 0;
            MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h);
            UINT32 num = 0, den = 1;
            MFGetAttributeRatio(cur.Get(), MF_MT_FRAME_RATE, &num, &den);
            const char* subName = "?";
            if (g == MFVideoFormat_NV12) { outLayout_ = Subtype::NV12; subName = "NV12"; }
            else if (g == MFVideoFormat_YUY2) { outLayout_ = Subtype::YUY2; subName = "YUY2"; }
            else if (g == MFVideoFormat_MJPG) { subName = "MJPG"; }
            UVC_LOGI("  Current output type: %s %ux%u @ %u/%u",
                     subName, w, h, num, den);
        }
    }

    // 6. Pre-create CPU upload textures.
    if (outLayout_ == Subtype::YUY2) {
        EnsureYuy2Pool(fmt.width, fmt.height);
        UVC_LOGI("  YUY2 upload texture: %ux%u (G8R8_G8B8_UNORM, DYNAMIC)",
                 fmt.width, fmt.height);
    } else if (outLayout_ == Subtype::NV12) {
        EnsureNv12Pool(fmt.width, fmt.height);
    }

    stats_.decoderIsHardware.store(IsHardwareDecoder(reader_.Get()),
                                   std::memory_order_relaxed);

    // 7. Spawn capture thread.
    stop_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this]() { CaptureThreadProc(); });
    UVC_LOGI("  Capture thread spawned");

    SetStatus(std::string("Streaming: ") + fmt.label());
}

void WmfCapture::CaptureThreadProc() try {
    SetThreadDescription(GetCurrentThread(), L"uvc.Capture");
    UVC_LOGI("[capture-thread] start (priority=normal until first frame)");

    // Defer MMCSS / TIME_CRITICAL until the first successful ReadSample.
    // Some camera drivers behave badly when WMF/COM calls fan in from a
    // real-time priority thread before the source is fully running.
    std::optional<Mmcss> mmcss;

    // Cache the YUY2 source stride from current type (in bytes per row).
    UINT32 yuyDefaultStride = 0;
    if (outLayout_ == Subtype::YUY2 && reader_) {
        ComPtr<IMFMediaType> cur;
        if (SUCCEEDED(reader_->GetCurrentMediaType(kStreamIdx, &cur))) {
            UINT32 v = 0;
            if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &v))) {
                yuyDefaultStride = v;
                UVC_LOGI("[capture-thread] YUY2 default stride=%u", v);
            }
        }
    }

    bool firstFrameLogged = false;
    uint64_t loopCount = 0;

    auto readSourceSample = [&](ComPtr<IMFSample>& out, LONGLONG* ts) -> HRESULT {
        DWORD streamFlags = 0;
        LONGLONG localTs = 0;
        HRESULT hr = reader_->ReadSample(kStreamIdx, 0, nullptr,
                                         &streamFlags, &localTs, &out);
        if (ts) *ts = localTs;
        if (FAILED(hr)) {
            stats_.readSampleErrors.fetch_add(1, std::memory_order_relaxed);
            UVC_LOGE("[capture-thread] ReadSample failed: %s", HrToString(hr).c_str());
            return hr;
        }
        if (streamFlags & MF_SOURCE_READERF_ENDOFSTREAM) {
            UVC_LOGI("[capture-thread] End-of-stream");
            return MF_E_END_OF_STREAM;
        }
        if (streamFlags & MF_SOURCE_READERF_ERROR) {
            stats_.readSampleErrors.fetch_add(1, std::memory_order_relaxed);
            return E_FAIL;
        }
        if (streamFlags & MF_SOURCE_READERF_STREAMTICK) {
            out.Reset();
        }
        if (streamFlags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            ComPtr<IMFMediaType> cur;
            if (SUCCEEDED(reader_->GetCurrentMediaType(kStreamIdx, &cur))) {
                GUID g{};
                cur->GetGUID(MF_MT_SUBTYPE, &g);
                if (g == MFVideoFormat_NV12) outLayout_ = Subtype::NV12;
                else if (g == MFVideoFormat_YUY2) outLayout_ = Subtype::YUY2;
            }
        }
        return S_OK;
    };

    while (!stop_.load(std::memory_order_acquire)) {
        ComPtr<IMFSample> sample;
        LONGLONG ts = 0;

        if (hwDec_.IsOpen() && hwDec_.IsAsync()) {
            // Async event-driven HW MFT: the MFT signals METransformNeedInput
            // when it wants a fresh MJPG sample, and METransformHaveOutput
            // when a decoded NV12 sample is ready.
            auto kind = hwDec_.WaitNextEvent();
            if (kind == HwMjpgDecoder::EventKind::Shutdown) break;
            if (kind == HwMjpgDecoder::EventKind::NeedInput) {
                ComPtr<IMFSample> mjpg;
                LONGLONG mjpgTs = 0;
                HRESULT rhr = readSourceSample(mjpg, &mjpgTs);
                if (rhr == MF_E_END_OF_STREAM) break;
                if (FAILED(rhr)) break;
                if (!mjpg) continue;
                HRESULT phr = hwDec_.ProcessInput(mjpg.Get());
                if (FAILED(phr)) {
                    UVC_LOGE("[capture-thread] HW ProcessInput failed: %s",
                             HrToString(phr).c_str());
                }
                continue;  // wait for next event (HaveOutput)
            }
            if (kind == HwMjpgDecoder::EventKind::HaveOutput) {
                HRESULT ohr = hwDec_.ProcessOutput(sample);
                if (FAILED(ohr) || !sample) {
                    UVC_LOGW("[capture-thread] HW ProcessOutput: %s",
                             HrToString(ohr).c_str());
                    continue;
                }
                sample->GetSampleTime(&ts);
            } else {
                continue;
            }
        } else {
            HRESULT rhr = readSourceSample(sample, &ts);
            if (rhr == MF_E_END_OF_STREAM) break;
            if (FAILED(rhr)) break;
            if (!sample) continue;

            if (hwDec_.IsOpen() && !hwDec_.IsAsync()) {
                HRESULT phr = hwDec_.ProcessInput(sample.Get());
                if (FAILED(phr)) {
                    UVC_LOGE("[capture-thread] HW(sync) ProcessInput: %s",
                             HrToString(phr).c_str());
                    continue;
                }
                ComPtr<IMFSample> decoded;
                HRESULT ohr = hwDec_.ProcessOutput(decoded);
                if (ohr == MF_E_TRANSFORM_NEED_MORE_INPUT) continue;
                if (FAILED(ohr) || !decoded) {
                    UVC_LOGE("[capture-thread] HW(sync) ProcessOutput: %s",
                             HrToString(ohr).c_str());
                    continue;
                }
                sample = std::move(decoded);
                sample->GetSampleTime(&ts);
            }
        }

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->GetBufferByIndex(0, &buf))) {
            UVC_LOGW("[capture-thread] GetBufferByIndex failed");
            continue;
        }
        ++loopCount;

        auto frame = std::make_unique<CapturedFrame>();
        frame->layout = (outLayout_ == Subtype::NV12) ? FrameLayout::NV12 : FrameLayout::YUY2;
        frame->width  = current_.width;
        frame->height = current_.height;
        frame->fpsNum = current_.fpsNum;
        frame->fpsDen = current_.fpsDen;
        frame->sampleTimestamp100ns = ts;
        frame->captureQpc = qpc_now();

        // Prefer zero-copy GPU path via IMFDXGIBuffer.
        ComPtr<IMFDXGIBuffer> dxgiBuf;
        if (SUCCEEDED(buf.As(&dxgiBuf))) {
            ComPtr<ID3D11Texture2D> tex;
            if (SUCCEEDED(dxgiBuf->GetResource(IID_PPV_ARGS(&tex)))) {
                UINT subres = 0;
                dxgiBuf->GetSubresourceIndex(&subres);
                frame->texture = std::move(tex);
                frame->subresourceIndex = subres;
                frame->mfSample = sample;  // keeps texture pool slot alive
                stats_.deliveringDXGI.store(true, std::memory_order_relaxed);

                if (!firstFrameLogged && frame->texture) {
                    D3D11_TEXTURE2D_DESC td{};
                    frame->texture->GetDesc(&td);
                    UVC_LOGI("[capture-thread] FIRST frame (DXGI): tex %ux%u  "
                             "fmt=0x%x  array=%u  mips=%u  bind=0x%x  "
                             "usage=%u  cpuAccess=0x%x  misc=0x%x  subres=%u",
                             td.Width, td.Height, td.Format, td.ArraySize,
                             td.MipLevels, td.BindFlags, td.Usage,
                             td.CPUAccessFlags, td.MiscFlags, subres);
                    if (!(td.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
                        UVC_LOGE("[capture-thread] Decoder texture lacks "
                                 "BIND_SHADER_RESOURCE — SRV creation will fail.");
                    }
                    firstFrameLogged = true;
                }
            } else {
                UVC_LOGW("[capture-thread] IMFDXGIBuffer::GetResource failed");
            }
        }

        // Fallback A: NV12 from a system-memory buffer (decoder isn't
        // D3D11-aware). Upload to two persistent textures: Y as R8, UV as R8G8.
        if (!frame->texture && outLayout_ == Subtype::NV12) {
            stats_.deliveringDXGI.store(false, std::memory_order_relaxed);

            BYTE* base = nullptr;
            DWORD maxLen = 0, curLen = 0;
            LONG  pitch  = 0;
            bool  bottomUp = false;
            ComPtr<IMF2DBuffer> buf2d;
            bool locked2d = false;
            if (SUCCEEDED(buf.As(&buf2d))) {
                BYTE* p = nullptr;
                if (SUCCEEDED(buf2d->Lock2D(&p, &pitch))) {
                    base = p;
                    locked2d = true;
                    buf2d->GetContiguousLength(&curLen);
                }
            }
            if (!base) {
                HRESULT lhr = buf->Lock(&base, &maxLen, &curLen);
                if (FAILED(lhr)) {
                    UVC_LOGW("[capture-thread] NV12 Lock failed: %s",
                             HrToString(lhr).c_str());
                    continue;
                }
                INT32 sStride = 0;
                ComPtr<IMFMediaType> cur;
                if (SUCCEEDED(reader_->GetCurrentMediaType(kStreamIdx, &cur))) {
                    UINT32 raw = 0;
                    if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw))) {
                        sStride = static_cast<INT32>(raw);
                    }
                }
                pitch = sStride ? sStride : static_cast<LONG>(frame->width);
            }
            if (pitch < 0) {
                bottomUp = true;
                pitch    = -pitch;
            }

            EnsureNv12Pool(frame->width, frame->height);

            // Pick the next pool slot. Capture rotates through textures so
            // the renderer's in-use texture (held via CapturedFrame ComPtr)
            // is never the one we're currently writing.
            const size_t slot = nv12Cursor_;
            nv12Cursor_ = (nv12Cursor_ + 1) % kPoolSize;
            ID3D11Texture2D* targetY  = nv12PoolY_[slot].Get();
            ID3D11Texture2D* targetUV = nv12PoolUV_[slot].Get();

            // In NV12: Y plane is `pitch * height` bytes, UV plane follows.
            const BYTE* yPlane  = base;
            const BYTE* uvPlane = base + static_cast<size_t>(pitch) * frame->height;

            UINT yRowPitch = 0, uvRowPitch = 0;
            auto copyPlane = [&](ID3D11Texture2D* tex, const BYTE* src,
                                 uint32_t rows, size_t bytesPerRow,
                                 const char* tag, UINT* outRowPitch) {
                D3D11_MAPPED_SUBRESOURCE m{};
                HRESULT mhr = ctx_->context()->Map(
                    tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
                if (FAILED(mhr)) {
                    UVC_LOGE("[capture-thread] Map(%s) failed: %s",
                             tag, HrToString(mhr).c_str());
                    if (outRowPitch) *outRowPitch = 0;
                    return;
                }
                if (outRowPitch) *outRowPitch = m.RowPitch;
                BYTE* d = static_cast<BYTE*>(m.pData);
                if (!bottomUp) {
                    for (uint32_t r = 0; r < rows; ++r) {
                        std::memcpy(d + r * m.RowPitch,
                                    src + r * pitch, bytesPerRow);
                    }
                } else {
                    for (uint32_t r = 0; r < rows; ++r) {
                        const uint32_t srcRow = rows - 1 - r;
                        std::memcpy(d + r * m.RowPitch,
                                    src + srcRow * pitch, bytesPerRow);
                    }
                }
                ctx_->context()->Unmap(tex, 0);
            };

            copyPlane(targetY,  yPlane,  frame->height,      frame->width, "NV12 Y",  &yRowPitch);
            copyPlane(targetUV, uvPlane, frame->height / 2,  frame->width, "NV12 UV", &uvRowPitch);

            if (locked2d) buf2d->Unlock2D();
            else buf->Unlock();

            frame->texture       = nv12PoolY_[slot];
            frame->textureChroma = nv12PoolUV_[slot];

            if (!firstFrameLogged) {
                const size_t expectedY  = static_cast<size_t>(frame->width) * frame->height;
                const size_t expectedUV = expectedY / 2;
                const size_t expectedTotal = expectedY + expectedUV;
                UVC_LOGI("[capture-thread] FIRST frame (CPU NV12): "
                         "%ux%u  bufLen=%u  pitch=%ld  expectedBytes=%zu  "
                         "bottomUp=%d  via2D=%d  dstPitch Y=%u UV=%u",
                         frame->width, frame->height,
                         curLen, pitch, expectedTotal,
                         (int)bottomUp, (int)locked2d, yRowPitch, uvRowPitch);
                if (curLen != 0 && curLen < expectedTotal) {
                    UVC_LOGW("[capture-thread] NV12 buffer length %u < expected %zu — "
                             "only the first portion is valid!",
                             curLen, expectedTotal);
                }
                // Sample bytes across the Y plane to verify content beyond row 0.
                auto sampleRow = [&](uint32_t row) -> int {
                    int nonZero = 0;
                    const BYTE* p = yPlane + static_cast<size_t>(row) * pitch;
                    for (uint32_t c = 0; c < frame->width; c += 32) {
                        if (p[c] != 0) ++nonZero;
                    }
                    return nonZero;
                };
                const uint32_t samplesPerRow = (frame->width + 31) / 32;
                UVC_LOGI("[capture-thread] Y-plane non-zero sample count "
                         "(out of %u per row): "
                         "row0=%d row100=%d row500=%d row%u=%d",
                         samplesPerRow,
                         sampleRow(0), sampleRow(100), sampleRow(500),
                         frame->height - 1, sampleRow(frame->height - 1));
                firstFrameLogged = true;
            }
        }

        // Fallback B: system-memory buffer (typical for YUY2 passthrough).
        if (!frame->texture && outLayout_ == Subtype::YUY2) {
            stats_.deliveringDXGI.store(false, std::memory_order_relaxed);

            BYTE* base = nullptr;
            DWORD maxLen = 0, curLen = 0;
            LONG  pitch  = 0;
            bool  bottomUp = false;
            ComPtr<IMF2DBuffer> buf2d;
            bool locked2d = false;
            if (SUCCEEDED(buf.As(&buf2d))) {
                BYTE* p = nullptr;
                if (SUCCEEDED(buf2d->Lock2D(&p, &pitch))) {
                    base = p;
                    locked2d = true;
                    buf2d->GetContiguousLength(&curLen);
                }
            }
            if (!base) {
                HRESULT lhr = buf->Lock(&base, &maxLen, &curLen);
                if (FAILED(lhr)) {
                    UVC_LOGW("[capture-thread] YUY2 Lock failed: %s",
                             HrToString(lhr).c_str());
                    continue;
                }
                // Pull a possibly-negative INT32 stride directly.
                INT32 sStride = 0;
                ComPtr<IMFMediaType> cur;
                if (SUCCEEDED(reader_->GetCurrentMediaType(kStreamIdx, &cur))) {
                    UINT32 raw = 0;
                    if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw))) {
                        sStride = static_cast<INT32>(raw);
                    }
                }
                pitch = sStride ? sStride : static_cast<LONG>(frame->width) * 2;
            }
            if (pitch < 0) {
                bottomUp = true;
                pitch    = -pitch;
                // Bottom-up: the buffer's first byte is the BOTTOM scanline.
                // Reading row R from src starts at base + R * pitch but
                // the row we get is image-row (H-1-R). We compensate at
                // copy time by walking backwards instead of flipping UV.
            }

            EnsureYuy2Pool(frame->width, frame->height);

            const size_t slot = yuy2Cursor_;
            yuy2Cursor_ = (yuy2Cursor_ + 1) % kPoolSize;
            ID3D11Texture2D* target = yuy2Pool_[slot].Get();

            D3D11_MAPPED_SUBRESOURCE mapped{};
            HRESULT mhr = ctx_->context()->Map(
                target, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
            if (SUCCEEDED(mhr)) {
                const size_t copyBytes = static_cast<size_t>(frame->width) * 2;
                BYTE* d = static_cast<BYTE*>(mapped.pData);
                if (!bottomUp) {
                    for (uint32_t r = 0; r < frame->height; ++r) {
                        std::memcpy(d + r * mapped.RowPitch,
                                    base + r * pitch,
                                    copyBytes);
                    }
                } else {
                    for (uint32_t r = 0; r < frame->height; ++r) {
                        const uint32_t srcRow = frame->height - 1 - r;
                        std::memcpy(d + r * mapped.RowPitch,
                                    base + srcRow * pitch,
                                    copyBytes);
                    }
                }
                ctx_->context()->Unmap(target, 0);
                frame->texture = yuy2Pool_[slot];

                if (!firstFrameLogged) {
                    UVC_LOGI("[capture-thread] FIRST frame (YUY2 CPU upload): "
                             "%ux%u  bufLen=%u  pitch=%ld  dstPitch=%u  "
                             "expectedBytes=%zu  bottomUp=%d  via2D=%d",
                             frame->width, frame->height,
                             curLen, pitch, mapped.RowPitch,
                             copyBytes * frame->height,
                             (int)bottomUp, (int)locked2d);
                    const size_t expectedBytes = copyBytes * frame->height;
                    if (curLen != 0 && curLen < expectedBytes) {
                        UVC_LOGW("[capture-thread] Buffer length %u is smaller "
                                 "than expected %zu — only first %u bytes valid!",
                                 curLen, expectedBytes, curLen);
                    }
                    firstFrameLogged = true;
                }
            } else {
                UVC_LOGE("[capture-thread] Map(YUY2 dynamic tex) failed: %s",
                         HrToString(mhr).c_str());
            }
            if (locked2d) buf2d->Unlock2D();
            else buf->Unlock();
        }

        if (!frame->texture) {
            UVC_LOGW("[capture-thread] sample without usable texture "
                     "(layout=%s, hasDXGI=%d) — dropping",
                     SubtypeLabel(outLayout_),
                     stats_.deliveringDXGI.load() ? 1 : 0);
            continue;
        }

        stats_.lastSampleQpc.store(frame->captureQpc, std::memory_order_relaxed);
        CapturedFrame* old = slot_->publish(frame.release());
        const bool dropped = (old != nullptr);
        delete old;
        slot_->note_produced(dropped);
        stats_.framesProduced.fetch_add(1, std::memory_order_relaxed);
        if (dropped) stats_.framesDropped.fetch_add(1, std::memory_order_relaxed);

        // Once the source is reliably producing frames, elevate scheduling
        // priority for jitter-free pacing.
        if (!mmcss) {
            mmcss.emplace(L"Capture");
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            UVC_LOGI("[capture-thread] elevated to MMCSS Capture / TIME_CRITICAL  (mmcss=%s)",
                     mmcss->ok() ? "ok" : "no");
        }
    }

    UVC_LOGI("[capture-thread] exit  loops=%llu  produced=%llu  dropped=%llu",
             (unsigned long long)loopCount,
             (unsigned long long)stats_.framesProduced.load(),
             (unsigned long long)stats_.framesDropped.load());
    running_.store(false, std::memory_order_release);
} catch (const std::exception& e) {
    UVC_LOGE("[capture-thread] uncaught exception: %s", e.what());
    running_.store(false, std::memory_order_release);
} catch (...) {
    UVC_LOGE("[capture-thread] uncaught non-std exception");
    running_.store(false, std::memory_order_release);
}

void WmfCapture::SetStatus(std::string s) {
    std::lock_guard<std::mutex> lk(statusMu_);
    status_ = std::move(s);
}

std::string WmfCapture::LastStatus() const {
    std::lock_guard<std::mutex> lk(statusMu_);
    return status_;
}

}  // namespace uvc
