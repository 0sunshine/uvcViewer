#pragma once

#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <mutex>
#include <string>

#include <windows.h>

namespace uvc {

enum class LogLevel : uint8_t { Trace = 0, Info, Warn, Error };
const char* LogLevelName(LogLevel l);

struct LogEntry {
    int64_t      tQpc;
    LogLevel     level;
    DWORD        threadId;
    std::string  text;
};

class LogBuffer {
public:
    static constexpr size_t kCap = 256;

    static LogBuffer& Instance() { static LogBuffer b; return b; }

    void Push(LogLevel lvl, std::string text);

    // Caller passes a callback; we hold the mutex briefly per entry.
    template <class Fn>
    void ForEach(Fn fn) const {
        std::lock_guard<std::mutex> lk(mu_);
        size_t count = filled_;
        size_t start = (filled_ == kCap) ? idx_ : 0;
        for (size_t i = 0; i < count; ++i) {
            fn(buf_[(start + i) % kCap]);
        }
    }

    // Random-access read of the i-th entry in chronological order. Returns
    // true if i < size(). Holds the mutex only for the entry copy.
    bool At(size_t i, LogEntry& out) const {
        std::lock_guard<std::mutex> lk(mu_);
        if (i >= filled_) return false;
        const size_t start = (filled_ == kCap) ? idx_ : 0;
        out = buf_[(start + i) % kCap];
        return true;
    }

    size_t size() const {
        std::lock_guard<std::mutex> lk(mu_);
        return filled_;
    }

    void Clear() {
        std::lock_guard<std::mutex> lk(mu_);
        idx_ = 0;
        filled_ = 0;
    }

    uint64_t totalEmitted() const { return total_.load(std::memory_order_relaxed); }

private:
    mutable std::mutex mu_;
    std::array<LogEntry, kCap> buf_{};
    size_t idx_ = 0;
    size_t filled_ = 0;
    std::atomic<uint64_t> total_{0};
};

void LogVA(LogLevel lvl, const char* fmt, va_list args);
void LogF(LogLevel lvl, const char* fmt, ...);

#define UVC_LOGT(...) ::uvc::LogF(::uvc::LogLevel::Trace, __VA_ARGS__)
#define UVC_LOGI(...) ::uvc::LogF(::uvc::LogLevel::Info,  __VA_ARGS__)
#define UVC_LOGW(...) ::uvc::LogF(::uvc::LogLevel::Warn,  __VA_ARGS__)
#define UVC_LOGE(...) ::uvc::LogF(::uvc::LogLevel::Error, __VA_ARGS__)

// Helper to render an HRESULT into a short hex string.
std::string HrToString(long hr);

}  // namespace uvc
