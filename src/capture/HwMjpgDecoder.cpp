#include "capture/HwMjpgDecoder.h"

#include <mferror.h>

#include "util/Log.h"

namespace uvc {

namespace {

std::string FriendlyNameOf(IMFActivate* act) {
    WCHAR* name = nullptr;
    UINT32 nameLen = 0;
    if (FAILED(act->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute,
                                       &name, &nameLen)) || !name) {
        return {};
    }
    char buf[256] = {};
    WideCharToMultiByte(CP_UTF8, 0, name, -1, buf, sizeof(buf),
                        nullptr, nullptr);
    CoTaskMemFree(name);
    return buf;
}

}  // namespace

std::string HwMjpgDecoder::Initialize(IMFDXGIDeviceManager* dxgiManager,
                                      uint32_t width, uint32_t height,
                                      uint32_t fpsNum, uint32_t fpsDen) {
    Shutdown();
    width_  = width;
    height_ = height;
    fpsNum_ = fpsNum;
    fpsDen_ = fpsDen;

    MFT_REGISTER_TYPE_INFO inT  = { MFMediaType_Video, MFVideoFormat_MJPG };
    MFT_REGISTER_TYPE_INFO outT = { MFMediaType_Video, MFVideoFormat_NV12 };

    IMFActivate** mfts = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_DECODER,
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        &inT, &outT, &mfts, &count);
    if (FAILED(hr) || count == 0) {
        if (mfts) CoTaskMemFree(mfts);
        UVC_LOGW("HwMjpgDecoder: no HW SYNC MJPG MFT registered");
        return {};
    }

    std::string activatedName;
    HRESULT activationHr = E_FAIL;
    for (UINT32 i = 0; i < count; ++i) {
        std::string name = FriendlyNameOf(mfts[i]);
        UVC_LOGI("HwMjpgDecoder: trying [%u] %s",
                 i, name.empty() ? "(unnamed)" : name.c_str());
        HRESULT ahr = mfts[i]->ActivateObject(IID_PPV_ARGS(&mft_));
        if (SUCCEEDED(ahr)) {
            activationHr = S_OK;
            activatedName = std::move(name);
            break;
        }
        UVC_LOGW("  ActivateObject failed: %s", HrToString(ahr).c_str());
    }
    for (UINT32 i = 0; i < count; ++i) mfts[i]->Release();
    if (mfts) CoTaskMemFree(mfts);
    if (FAILED(activationHr)) {
        UVC_LOGE("HwMjpgDecoder: no MFT could be activated");
        return {};
    }
    UVC_LOGI("HwMjpgDecoder: activated [%s]", activatedName.c_str());

    // If this is an async MFT (Intel's HW JPEG MFT is — it's enumerated
    // under SYNCMFT but actually async), unlock it BEFORE doing anything
    // else, otherwise SET_D3D_MANAGER / SetInputType return 0xC00D6D77
    // (MF_E_TRANSFORM_ASYNC_LOCKED).
    {
        ComPtr<IMFAttributes> mftAttrs;
        if (SUCCEEDED(mft_->GetAttributes(&mftAttrs)) && mftAttrs) {
            UINT32 asyncFlag = 0;
            mftAttrs->GetUINT32(MF_TRANSFORM_ASYNC, &asyncFlag);
            if (asyncFlag) {
                HRESULT uhr = mftAttrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                UVC_LOGI("HwMjpgDecoder: async MFT — unlock=%s",
                         HrToString(uhr).c_str());
                isAsync_ = SUCCEEDED(uhr);
            } else {
                UVC_LOGI("HwMjpgDecoder: MFT reports SYNC");
            }
        }
        // For async MFTs we drive ProcessInput/Output via media events.
        if (isAsync_) {
            HRESULT qhr = mft_.As(&eventGen_);
            if (FAILED(qhr) || !eventGen_) {
                UVC_LOGE("HwMjpgDecoder: async MFT but no IMFMediaEventGenerator");
                Shutdown();
                return {};
            }
        }
    }

    // Hand the D3D manager to the MFT. Not all HW MJPG MFTs honour it — we
    // detect by inspecting the output buffer afterwards.
    if (dxgiManager) {
        HRESULT mhr = mft_->ProcessMessage(
            MFT_MESSAGE_SET_D3D_MANAGER,
            reinterpret_cast<ULONG_PTR>(dxgiManager));
        if (FAILED(mhr)) {
            UVC_LOGW("HwMjpgDecoder: SET_D3D_MANAGER failed (%s) — "
                     "falling back to system-memory output",
                     HrToString(mhr).c_str());
        } else {
            UVC_LOGI("HwMjpgDecoder: SET_D3D_MANAGER ok");
        }
    }

    // Configure input media type: MJPG with frame size and rate.
    HR(MFCreateMediaType(&inputType_));
    HR(inputType_->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    HR(inputType_->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_MJPG));
    HR(MFSetAttributeSize(inputType_.Get(), MF_MT_FRAME_SIZE, width_, height_));
    HR(MFSetAttributeRatio(inputType_.Get(), MF_MT_FRAME_RATE, fpsNum_, fpsDen_));
    HR(inputType_->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    HR(inputType_->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
    HRESULT shr = mft_->SetInputType(0, inputType_.Get(), 0);
    if (FAILED(shr)) {
        UVC_LOGE("HwMjpgDecoder: SetInputType failed: %s", HrToString(shr).c_str());
        Shutdown();
        return {};
    }

    // Pick an output type that the MFT advertises. Most HW MJPG MFTs offer
    // NV12 as the first available output type; iterate to be safe.
    bool outOk = false;
    for (DWORD i = 0; ; ++i) {
        ComPtr<IMFMediaType> avail;
        HRESULT ghr = mft_->GetOutputAvailableType(0, i, &avail);
        if (ghr == MF_E_NO_MORE_TYPES) break;
        if (FAILED(ghr)) continue;
        GUID sub{};
        avail->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub != MFVideoFormat_NV12) continue;
        // Decorate with our chosen frame size / rate.
        HR(MFSetAttributeSize(avail.Get(), MF_MT_FRAME_SIZE, width_, height_));
        HR(MFSetAttributeRatio(avail.Get(), MF_MT_FRAME_RATE, fpsNum_, fpsDen_));
        HR(avail->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
        HRESULT sothr = mft_->SetOutputType(0, avail.Get(), 0);
        if (SUCCEEDED(sothr)) {
            outputType_ = avail;
            outOk = true;
            UVC_LOGI("HwMjpgDecoder: SetOutputType(NV12 %ux%u) ok at index %lu",
                     width_, height_, (unsigned long)i);
            break;
        } else {
            UVC_LOGT("  output candidate %lu rejected: %s",
                     (unsigned long)i, HrToString(sothr).c_str());
        }
    }
    if (!outOk) {
        UVC_LOGE("HwMjpgDecoder: no NV12 output type accepted");
        Shutdown();
        return {};
    }

    HR(mft_->GetOutputStreamInfo(0, &outputInfo_));
    mftProvidesSamples_ = (outputInfo_.dwFlags &
        (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
         MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    UVC_LOGI("HwMjpgDecoder: output stream cbSize=%lu  flags=0x%lx  "
             "providesSamples=%d",
             (unsigned long)outputInfo_.cbSize,
             (unsigned long)outputInfo_.dwFlags,
             (int)mftProvidesSamples_);

    HR(mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0));
    HR(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    HR(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));

    // We figure out whether the MFT delivers DXGI buffers when the first
    // output sample arrives — record what we currently believe.
    deliversDxgi_ = (dxgiManager != nullptr);
    return activatedName;
}

void HwMjpgDecoder::Shutdown() noexcept {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    }
    eventGen_.Reset();
    outputType_.Reset();
    inputType_.Reset();
    mft_.Reset();
    outputInfo_ = {};
    isAsync_ = false;
    deliversDxgi_ = false;
    mftProvidesSamples_ = false;
}

HwMjpgDecoder::EventKind HwMjpgDecoder::WaitNextEvent(DWORD /*timeoutMs*/) {
    if (!eventGen_) return EventKind::None;
    ComPtr<IMFMediaEvent> evt;
    HRESULT hr = eventGen_->GetEvent(0 /*MF_EVENT_FLAG_NO_WAIT=0 means blocking*/,
                                     &evt);
    if (FAILED(hr) || !evt) return EventKind::Shutdown;
    MediaEventType type = MEUnknown;
    evt->GetType(&type);
    switch (type) {
        case METransformNeedInput:                 return EventKind::NeedInput;
        case METransformHaveOutput:                return EventKind::HaveOutput;
        case METransformDrainComplete:             return EventKind::Shutdown;
        case METransformMarker:                    return EventKind::None;
        case METransformInputStreamStateChanged:   return EventKind::FormatChange;
        default:                                   return EventKind::None;
    }
}

void HwMjpgDecoder::Cancel() {
    if (!mft_) return;
    // Telling the MFT we're done feeding it forces it to drain any in-flight
    // work and fire METransformDrainComplete — which our WaitNextEvent maps
    // to Shutdown, so the capture loop unblocks and exits.
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
}

HRESULT HwMjpgDecoder::ProcessInput(IMFSample* mjpgSample) {
    if (!mft_) return E_NOT_VALID_STATE;
    return mft_->ProcessInput(0, mjpgSample, 0);
}

HRESULT HwMjpgDecoder::ProcessOutput(ComPtr<IMFSample>& outSample) {
    outSample.Reset();
    if (!mft_) return E_NOT_VALID_STATE;

    MFT_OUTPUT_DATA_BUFFER buf{};
    buf.dwStreamID = 0;

    ComPtr<IMFSample> allocated;
    if (!mftProvidesSamples_) {
        // Allocate a sample with an aligned memory buffer big enough.
        HR(MFCreateSample(&allocated));
        ComPtr<IMFMediaBuffer> mb;
        HR(MFCreateAlignedMemoryBuffer(
            outputInfo_.cbSize ? outputInfo_.cbSize : (width_ * height_ * 3 / 2),
            outputInfo_.cbAlignment ? outputInfo_.cbAlignment - 1 : 0,
            &mb));
        HR(allocated->AddBuffer(mb.Get()));
        buf.pSample = allocated.Get();
    }

    DWORD status = 0;
    HRESULT hr = mft_->ProcessOutput(0, 1, &buf, &status);

    if (buf.pEvents) {
        buf.pEvents->Release();
        buf.pEvents = nullptr;
    }

    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        // Output type changed — renegotiate.
        if (buf.pSample && !allocated) buf.pSample->Release();
        return ReconfigureOutput();
    }
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
        if (buf.pSample && !allocated) buf.pSample->Release();
        return hr;
    }
    if (FAILED(hr)) {
        if (buf.pSample && !allocated) buf.pSample->Release();
        return hr;
    }

    if (mftProvidesSamples_) {
        outSample.Attach(buf.pSample);
    } else {
        outSample = std::move(allocated);
    }

    // Detect whether the MFT actually gave us a DXGI buffer.
    if (outSample) {
        ComPtr<IMFMediaBuffer> mb;
        if (SUCCEEDED(outSample->GetBufferByIndex(0, &mb))) {
            ComPtr<IMFDXGIBuffer> dxgi;
            deliversDxgi_ = SUCCEEDED(mb.As(&dxgi));
        }
    }
    return S_OK;
}

HRESULT HwMjpgDecoder::ReconfigureOutput() {
    if (!mft_) return E_NOT_VALID_STATE;
    for (DWORD i = 0; ; ++i) {
        ComPtr<IMFMediaType> avail;
        HRESULT hr = mft_->GetOutputAvailableType(0, i, &avail);
        if (hr == MF_E_NO_MORE_TYPES) break;
        if (FAILED(hr)) continue;
        GUID sub{};
        avail->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub != MFVideoFormat_NV12) continue;
        MFSetAttributeSize(avail.Get(), MF_MT_FRAME_SIZE, width_, height_);
        MFSetAttributeRatio(avail.Get(), MF_MT_FRAME_RATE, fpsNum_, fpsDen_);
        avail->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        HRESULT shr = mft_->SetOutputType(0, avail.Get(), 0);
        if (SUCCEEDED(shr)) {
            outputType_ = avail;
            mft_->GetOutputStreamInfo(0, &outputInfo_);
            return S_OK;
        }
    }
    return E_FAIL;
}

}  // namespace uvc
