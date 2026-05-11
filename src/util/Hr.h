#pragma once

#include <wrl/client.h>
#include <stdexcept>
#include <string>
#include <system_error>
#include <comdef.h>

namespace uvc {

template <class T>
using ComPtr = Microsoft::WRL::ComPtr<T>;

class HrError : public std::runtime_error {
public:
    HrError(HRESULT hr, const char* expr, const char* file, int line)
        : std::runtime_error(format(hr, expr, file, line)), hr_(hr) {}
    HRESULT code() const noexcept { return hr_; }
private:
    static std::string format(HRESULT hr, const char* expr, const char* file, int line) {
        _com_error err(hr);
        char buf[1024];
        std::snprintf(buf, sizeof(buf), "%s:%d  %s  -> 0x%08lX  (%ws)",
                      file, line, expr, static_cast<unsigned long>(hr), err.ErrorMessage());
        return buf;
    }
    HRESULT hr_;
};

}  // namespace uvc

#define HR(expr)                                                                  \
    do {                                                                          \
        HRESULT _hr = (expr);                                                     \
        if (FAILED(_hr)) throw ::uvc::HrError(_hr, #expr, __FILE__, __LINE__);    \
    } while (0)

#define HR_RET(expr)                                                              \
    do {                                                                          \
        HRESULT _hr = (expr);                                                     \
        if (FAILED(_hr)) return _hr;                                              \
    } while (0)
