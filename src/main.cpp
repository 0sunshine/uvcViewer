#include <windows.h>
#include <cstdio>
#include <exception>

#include "app/App.h"

int WINAPI wWinMain(_In_ HINSTANCE hInst, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int nCmdShow) {
    int exitCode = 0;
    try {
        uvc::App app;
        app.Initialize(hInst, nCmdShow);
        exitCode = app.Run();
        app.Shutdown();
    } catch (const std::exception& e) {
        char buf[1024];
        std::snprintf(buf, sizeof(buf), "uvcViewer crashed:\n\n%s", e.what());
        MessageBoxA(nullptr, buf, "uvcViewer", MB_OK | MB_ICONERROR);
        exitCode = 1;
    } catch (...) {
        MessageBoxA(nullptr, "uvcViewer crashed (unknown exception).",
                    "uvcViewer", MB_OK | MB_ICONERROR);
        exitCode = 1;
    }
    return exitCode;
}
