#include "capture/FormatEnumerator.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <cstdio>

namespace uvc {

const char* SubtypeLabel(Subtype s) {
    switch (s) {
        case Subtype::MJPG:    return "MJPG";
        case Subtype::YUY2:    return "YUY2";
        case Subtype::NV12:    return "NV12";
        case Subtype::OTHER:   return "OTHER";
        case Subtype::Unknown: default: return "?";
    }
}

std::string VideoFormat::label() const {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s %u\xC3\x97%u @ %.3g fps",
                  SubtypeLabel(subtype), width, height, fps());
    return buf;
}

static Subtype Classify(const GUID& g) {
    if (g == MFVideoFormat_MJPG) return Subtype::MJPG;
    if (g == MFVideoFormat_YUY2) return Subtype::YUY2;
    if (g == MFVideoFormat_NV12) return Subtype::NV12;
    return Subtype::OTHER;
}

std::vector<VideoFormat> FormatEnumerator::Enumerate(IMFMediaSource* source) {
    std::vector<VideoFormat> out;
    if (!source) return out;

    ComPtr<IMFPresentationDescriptor> pd;
    HR(source->CreatePresentationDescriptor(&pd));

    DWORD streamCount = 0;
    HR(pd->GetStreamDescriptorCount(&streamCount));

    for (DWORD si = 0; si < streamCount; ++si) {
        BOOL selected = FALSE;
        ComPtr<IMFStreamDescriptor> sd;
        HR(pd->GetStreamDescriptorByIndex(si, &selected, &sd));

        ComPtr<IMFMediaTypeHandler> mh;
        HR(sd->GetMediaTypeHandler(&mh));

        GUID major{};
        HR(mh->GetMajorType(&major));
        if (major != MFMediaType_Video) continue;

        DWORD count = 0;
        HR(mh->GetMediaTypeCount(&count));
        for (DWORD t = 0; t < count; ++t) {
            ComPtr<IMFMediaType> type;
            HR(mh->GetMediaTypeByIndex(t, &type));

            VideoFormat f;
            f.typeIndex = t;

            GUID sub{};
            if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &sub))) continue;
            f.subtypeGuid = sub;
            f.subtype = Classify(sub);

            UINT32 w = 0, h = 0;
            if (FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h))) continue;
            f.width = w;
            f.height = h;

            UINT32 num = 0, den = 1;
            if (SUCCEEDED(MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &num, &den))) {
                f.fpsNum = num;
                f.fpsDen = den;
            }

            out.push_back(f);
        }
        // Only first video stream — most UVC devices expose one.
        break;
    }
    return out;
}

}  // namespace uvc
