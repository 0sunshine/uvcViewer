#pragma once

#include <string>
#include <vector>
#include "util/Hr.h"

struct IMFActivate;

namespace uvc {

struct DeviceInfo {
    std::wstring friendlyName;
    std::wstring symbolicLink;   // unique persistent identifier
    ComPtr<IMFActivate> activate;
};

class DeviceEnumerator {
public:
    // Returns a fresh list each call. The activates inside are addref'd.
    static std::vector<DeviceInfo> Enumerate();
};

}  // namespace uvc
