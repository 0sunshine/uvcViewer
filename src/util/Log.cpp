#include "util/Log.h"

#include "util/Stopwatch.h"

#include <comdef.h>
#include <cstdlib>

namespace uvc {

namespace {

FILE* OpenLogFile() {
    wchar_t path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return nullptr;
    // Strip trailing exe name to keep only the directory + trailing backslash.
    for (DWORD i = n; i > 0; --i) {
        if (path[i - 1] == L'\\' || path[i - 1] == L'/') { path[i] = 0; break; }
    }
    wchar_t full[MAX_PATH + 32];
    swprintf_s(full, L"%suvcViewer.log", path);
    FILE* f = nullptr;
    _wfopen_s(&f, full, L"w");
    if (f) {
        OutputDebugStringW(L"uvcViewer log file: ");
        OutputDebugStringW(full);
        OutputDebugStringW(L"\n");
        setvbuf(f, nullptr, _IONBF, 0);  // unbuffered → survives crash
    }
    return f;
}

FILE* gLogFile() {
    static FILE* f = OpenLogFile();
    return f;
}

}  // namespace

const char* LogLevelName(LogLevel l) {
    switch (l) {
        case LogLevel::Trace: return "T";
        case LogLevel::Info:  return "I";
        case LogLevel::Warn:  return "W";
        case LogLevel::Error: return "E";
    }
    return "?";
}

void LogBuffer::Push(LogLevel lvl, std::string text) {
    LogEntry e{};
    e.tQpc = qpc_now();
    e.level = lvl;
    e.threadId = GetCurrentThreadId();
    e.text = std::move(text);

    {
        std::lock_guard<std::mutex> lk(mu_);
        buf_[idx_] = std::move(e);
        idx_ = (idx_ + 1) % kCap;
        if (filled_ < kCap) ++filled_;
    }
    total_.fetch_add(1, std::memory_order_relaxed);
}

void LogVA(LogLevel lvl, const char* fmt, va_list args) {
    char stack[1024];
    va_list copy;
    va_copy(copy, args);
    int n = std::vsnprintf(stack, sizeof(stack), fmt, copy);
    va_end(copy);
    std::string out;
    if (n < 0) {
        out = fmt;
    } else if (n < (int)sizeof(stack)) {
        out.assign(stack, n);
    } else {
        out.resize(n);
        std::vsnprintf(out.data(), out.size() + 1, fmt, args);
    }
    OutputDebugStringA(out.c_str());
    OutputDebugStringA("\n");
    if (FILE* f = gLogFile()) {
        std::fprintf(f, "%8.1fms [%s] T%lu %s\n",
                     qpc_to_ms(qpc_now()),
                     LogLevelName(lvl),
                     (unsigned long)GetCurrentThreadId(),
                     out.c_str());
    }
    LogBuffer::Instance().Push(lvl, std::move(out));
}

void LogF(LogLevel lvl, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogVA(lvl, fmt, args);
    va_end(args);
}

// Tiny table of Media Foundation / DXGI HRESULTs that FormatMessage usually
// does not know how to render.
static const char* KnownErrorName(long hr) {
    switch (static_cast<unsigned long>(hr)) {
        case 0xC00D36B4: return "MF_E_INVALIDMEDIATYPE";
        case 0xC00D36B5: return "MF_E_NOTACCEPTING";
        case 0xC00D36B9: return "MF_E_NOT_INITIALIZED";
        case 0xC00D5212: return "MF_E_TOPO_CODEC_NOT_FOUND";
        case 0xC00D6D60: return "MF_E_NO_MORE_TYPES";
        case 0xC00D6D72: return "MF_E_TRANSFORM_NEED_MORE_INPUT";
        case 0xC00D7BD7: return "MF_E_HW_MFT_FAILED_START";
        case 0xC00D3704: return "MF_E_SHUTDOWN";
        case 0xC00DABE7: return "MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED";
        case 0xC00D4E85: return "MF_E_INVALIDREQUEST";
        case 0xC00D36BE: return "MF_E_HW_MFT_FAILED_START?";
        case 0x887A0005: return "DXGI_ERROR_DEVICE_REMOVED";
        case 0x887A0007: return "DXGI_ERROR_DEVICE_RESET";
        case 0x80004005: return "E_FAIL";
        case 0x80070005: return "E_ACCESSDENIED";
        case 0x8007001F: return "ERROR_GEN_FAILURE";
        case 0x80070057: return "E_INVALIDARG";
        case 0x80070490: return "ERROR_NOT_FOUND";
        default: return nullptr;
    }
}

std::string HrToString(long hr) {
    char hex[16];
    std::snprintf(hex, sizeof(hex), "0x%08lX", static_cast<unsigned long>(hr));

    char sysMsg[512] = {};
    DWORD n = FormatMessageA(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, static_cast<DWORD>(hr),
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        sysMsg, sizeof(sysMsg), nullptr);
    while (n > 0 && (sysMsg[n - 1] == '\n' || sysMsg[n - 1] == '\r' ||
                     sysMsg[n - 1] == ' '  || sysMsg[n - 1] == '.')) {
        sysMsg[--n] = 0;
    }

    const char* knownName = KnownErrorName(hr);

    std::string out = hex;
    if (knownName) { out += " ["; out += knownName; out += "]"; }
    if (n > 0)     { out += " ("; out += sysMsg;   out += ")"; }
    return out;
}

}  // namespace uvc
