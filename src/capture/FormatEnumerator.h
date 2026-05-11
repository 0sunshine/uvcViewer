#pragma once

#include <cstdint>
#include <guiddef.h>
#include <string>
#include <vector>
#include "util/Hr.h"

struct IMFMediaSource;

namespace uvc {

enum class Subtype : uint8_t {
    Unknown = 0,
    MJPG,
    YUY2,
    NV12,
    OTHER,
};

const char* SubtypeLabel(Subtype s);

struct VideoFormat {
    Subtype  subtype = Subtype::Unknown;
    GUID     subtypeGuid{};
    uint32_t width  = 0;
    uint32_t height = 0;
    uint32_t fpsNum = 0;     // numerator
    uint32_t fpsDen = 1;     // denominator
    uint32_t typeIndex = 0;  // raw index into MF native types

    double fps() const { return fpsDen ? double(fpsNum) / double(fpsDen) : 0.0; }
    std::string label() const;
};

class FormatEnumerator {
public:
    // Enumerates the first video stream of the given media source.
    static std::vector<VideoFormat> Enumerate(IMFMediaSource* source);
};

}  // namespace uvc
