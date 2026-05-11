#pragma once

#include <windows.h>
#include <avrt.h>

namespace uvc {

class Mmcss {
public:
    explicit Mmcss(const wchar_t* task = L"Capture") {
        DWORD index = 0;
        handle_ = AvSetMmThreadCharacteristicsW(task, &index);
        if (handle_) {
            AvSetMmThreadPriority(handle_, AVRT_PRIORITY_CRITICAL);
        }
    }
    ~Mmcss() {
        if (handle_) AvRevertMmThreadCharacteristics(handle_);
    }
    Mmcss(const Mmcss&) = delete;
    Mmcss& operator=(const Mmcss&) = delete;
    bool ok() const noexcept { return handle_ != nullptr; }
private:
    HANDLE handle_ = nullptr;
};

}  // namespace uvc
