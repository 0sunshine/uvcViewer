#pragma once

#include <windows.h>
#include <cstdint>

namespace uvc {

class Stopwatch {
public:
    Stopwatch() {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        freq_ = f.QuadPart;
    }
    int64_t now_qpc() const noexcept {
        LARGE_INTEGER c;
        QueryPerformanceCounter(&c);
        return c.QuadPart;
    }
    double to_ms(int64_t dt_qpc) const noexcept {
        return static_cast<double>(dt_qpc) * 1000.0 / static_cast<double>(freq_);
    }
    int64_t freq() const noexcept { return freq_; }
private:
    int64_t freq_ = 0;
};

inline Stopwatch& global_clock() {
    static Stopwatch s;
    return s;
}

inline int64_t qpc_now() { return global_clock().now_qpc(); }
inline double qpc_to_ms(int64_t dt) { return global_clock().to_ms(dt); }

}  // namespace uvc
