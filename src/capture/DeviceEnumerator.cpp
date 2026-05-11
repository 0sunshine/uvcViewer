#include "capture/DeviceEnumerator.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

namespace uvc {

std::vector<DeviceInfo> DeviceEnumerator::Enumerate() {
    std::vector<DeviceInfo> out;

    ComPtr<IMFAttributes> attrs;
    HR(MFCreateAttributes(&attrs, 1));
    HR(attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                      MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID));

    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HR(MFEnumDeviceSources(attrs.Get(), &activates, &count));

    out.reserve(count);
    for (UINT32 i = 0; i < count; ++i) {
        DeviceInfo info;
        info.activate = activates[i];

        WCHAR* name = nullptr;
        UINT32 nameLen = 0;
        if (SUCCEEDED(activates[i]->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &nameLen))) {
            info.friendlyName.assign(name, name + nameLen);
            CoTaskMemFree(name);
        }
        WCHAR* link = nullptr;
        UINT32 linkLen = 0;
        if (SUCCEEDED(activates[i]->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                &link, &linkLen))) {
            info.symbolicLink.assign(link, link + linkLen);
            CoTaskMemFree(link);
        }
        out.push_back(std::move(info));
    }
    if (activates) CoTaskMemFree(activates);
    return out;
}

}  // namespace uvc
