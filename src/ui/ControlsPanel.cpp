#include "ui/ControlsPanel.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>

#include "imgui.h"

#include "app/App.h"
#include "capture/DeviceEnumerator.h"
#include "capture/FormatEnumerator.h"
#include "capture/WmfCapture.h"
#include "render/Renderer.h"
#include "util/Log.h"
#include "util/Stopwatch.h"

namespace uvc {

void LatencyRing::compute(double& p50, double& p95, double& last) const {
    if (filled_ == 0) { p50 = p95 = last = 0.0; return; }
    last = buf_[(idx_ + kCap - 1) % kCap];
    std::array<double, kCap> tmp;
    std::copy(buf_.begin(), buf_.begin() + filled_, tmp.begin());
    std::sort(tmp.begin(), tmp.begin() + filled_);
    p50 = tmp[filled_ / 2];
    p95 = tmp[(filled_ * 95) / 100];
}

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int sz = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                 nullptr, 0, nullptr, nullptr);
    std::string s(sz, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                        s.data(), sz, nullptr, nullptr);
    return s;
}

// Picks the unique subtypes (in stable order) from a format list.
std::vector<Subtype> UniqueSubtypes(const std::vector<VideoFormat>& fmts) {
    std::vector<Subtype> out;
    for (auto& f : fmts) {
        if (std::find(out.begin(), out.end(), f.subtype) == out.end())
            out.push_back(f.subtype);
    }
    return out;
}

struct WH { uint32_t w, h; bool operator==(const WH& o) const { return w == o.w && h == o.h; } };

std::vector<WH> UniqueRes(const std::vector<VideoFormat>& fmts, Subtype st) {
    std::vector<WH> out;
    for (auto& f : fmts) {
        if (f.subtype != st) continue;
        WH r{f.width, f.height};
        if (std::find(out.begin(), out.end(), r) == out.end()) out.push_back(r);
    }
    std::sort(out.begin(), out.end(), [](const WH& a, const WH& b) {
        return (uint64_t)a.w * a.h > (uint64_t)b.w * b.h;
    });
    return out;
}

std::vector<std::pair<uint32_t, uint32_t>> UniqueFps(
    const std::vector<VideoFormat>& fmts, Subtype st, WH res) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    for (auto& f : fmts) {
        if (f.subtype != st) continue;
        if (f.width != res.w || f.height != res.h) continue;
        std::pair<uint32_t, uint32_t> p{f.fpsNum, f.fpsDen};
        if (std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
    }
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) {
        double fa = a.second ? double(a.first) / a.second : 0.0;
        double fb = b.second ? double(b.first) / b.second : 0.0;
        return fa > fb;
    });
    return out;
}

}  // namespace

void ControlsPanel::Render(App& app) {
    ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(380, 0), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("uvcViewer", nullptr,
                      ImGuiWindowFlags_AlwaysAutoResize |
                      ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }

    // ---------------- Device ----------------
    ImGui::SeparatorText("Device");
    const auto& devices = app.devices();

    std::vector<std::string> devLabels;
    devLabels.reserve(devices.size());
    for (auto& d : devices) devLabels.push_back(WideToUtf8(d.friendlyName));

    int devIdx = app.selectedDeviceIndex();
    const char* devPreview = (devIdx >= 0 && devIdx < (int)devLabels.size())
                                 ? devLabels[devIdx].c_str()
                                 : "(none)";
    if (ImGui::BeginCombo("##device", devPreview)) {
        for (int i = 0; i < (int)devLabels.size(); ++i) {
            bool sel = (i == devIdx);
            if (ImGui::Selectable(devLabels[i].c_str(), sel)) {
                app.SelectDevice(i);
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button("Refresh")) {
        app.RefreshDevices();
    }

    // ---------------- Format / Resolution / FPS ----------------
    const auto& formats = app.formats();
    auto subs = UniqueSubtypes(formats);

    ImGui::SeparatorText("Capture format");

    int subIdx = app.uiSubtypeIndex();
    if (subIdx < 0 || subIdx >= (int)subs.size()) subIdx = subs.empty() ? -1 : 0;

    if (ImGui::BeginCombo("Subtype",
                          (subIdx >= 0) ? SubtypeLabel(subs[subIdx]) : "(no formats)")) {
        for (int i = 0; i < (int)subs.size(); ++i) {
            bool sel = (i == subIdx);
            if (ImGui::Selectable(SubtypeLabel(subs[i]), sel)) {
                app.SetUiSubtypeIndex(i);
                subIdx = i;
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    std::vector<WH> resList;
    if (subIdx >= 0) resList = UniqueRes(formats, subs[subIdx]);
    int resIdx = app.uiResIndex();
    if (resIdx < 0 || resIdx >= (int)resList.size()) resIdx = resList.empty() ? -1 : 0;

    char resBuf[64] = "(none)";
    if (resIdx >= 0)
        std::snprintf(resBuf, sizeof(resBuf), "%u\xC3\x97%u", resList[resIdx].w, resList[resIdx].h);
    if (ImGui::BeginCombo("Resolution", resBuf)) {
        for (int i = 0; i < (int)resList.size(); ++i) {
            char lbl[64];
            std::snprintf(lbl, sizeof(lbl), "%u\xC3\x97%u", resList[i].w, resList[i].h);
            bool sel = (i == resIdx);
            if (ImGui::Selectable(lbl, sel)) {
                app.SetUiResIndex(i);
                resIdx = i;
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    std::vector<std::pair<uint32_t, uint32_t>> fpsList;
    if (subIdx >= 0 && resIdx >= 0)
        fpsList = UniqueFps(formats, subs[subIdx], resList[resIdx]);
    int fpsIdx = app.uiFpsIndex();
    if (fpsIdx < 0 || fpsIdx >= (int)fpsList.size()) fpsIdx = fpsList.empty() ? -1 : 0;

    char fpsBuf[32] = "(none)";
    if (fpsIdx >= 0) {
        double f = fpsList[fpsIdx].second
                       ? double(fpsList[fpsIdx].first) / fpsList[fpsIdx].second
                       : 0.0;
        std::snprintf(fpsBuf, sizeof(fpsBuf), "%.3g fps", f);
    }
    if (ImGui::BeginCombo("FPS", fpsBuf)) {
        for (int i = 0; i < (int)fpsList.size(); ++i) {
            double f = fpsList[i].second
                           ? double(fpsList[i].first) / fpsList[i].second
                           : 0.0;
            char lbl[32];
            std::snprintf(lbl, sizeof(lbl), "%.3g fps", f);
            bool sel = (i == fpsIdx);
            if (ImGui::Selectable(lbl, sel)) {
                app.SetUiFpsIndex(i);
                fpsIdx = i;
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    bool canApply = devIdx >= 0 && subIdx >= 0 && resIdx >= 0 && fpsIdx >= 0;
    ImGui::BeginDisabled(!canApply);
    if (ImGui::Button("Apply", ImVec2(80, 0))) {
        const auto& res = resList[resIdx];
        const auto& fp = fpsList[fpsIdx];
        app.ApplyFormat(subs[subIdx], res.w, res.h, fp.first, fp.second);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!app.isStreaming());
    if (ImGui::Button("Stop", ImVec2(80, 0))) {
        app.StopCapture();
    }
    ImGui::EndDisabled();

    // ---------------- Render options ----------------
    ImGui::SeparatorText("Render");
    {
        bool vsync = app.vsync();
        if (ImGui::Checkbox("V-Sync", &vsync)) app.SetVsync(vsync);
        ImGui::SameLine();
        bool tearing = app.tearingAllowed();
        bool tearingSupported = app.tearingSupported();
        ImGui::BeginDisabled(!tearingSupported || vsync);
        if (ImGui::Checkbox("Allow Tearing", &tearing)) app.SetTearingAllowed(tearing);
        ImGui::EndDisabled();
        if (!tearingSupported) {
            ImGui::SameLine();
            ImGui::TextDisabled("(unsupported)");
        }
    }
    {
        static const char* names[] = {
            "BT.601 limited", "BT.709 limited", "BT.601 full", "BT.709 full"
        };
        int cs = static_cast<int>(app.colorSpace());
        if (ImGui::Combo("Color space", &cs, names, IM_ARRAYSIZE(names))) {
            app.SetColorSpace(static_cast<ColorSpace>(cs));
        }
    }
    {
        bool test = app.testPattern();
        if (ImGui::Checkbox("Test pattern (bypass texture)", &test)) {
            app.SetTestPattern(test);
        }
        if (test) {
            ImGui::SameLine();
            ImGui::TextDisabled("UV gradient");
        }
    }
    {
        bool hw = app.useHwDecoder();
        if (ImGui::Checkbox("Use HW MJPG decoder (Intel/etc.)", &hw)) {
            app.SetUseHwDecoder(hw);
            ImGui::SetTooltip("Takes effect on next Apply");
        }
        ImGui::SameLine();
        ImGui::TextDisabled(app.hwDecoderActive() ? "[active]" : "[off]");
    }

    // ---------------- Live stats ----------------
    ImGui::SeparatorText("Live stats");
    const auto& st = app.captureStats();
    const auto& slot = app.frameSlot();

    ImGui::Text("Streaming     : %s", app.isStreaming() ? "yes" : "no");
    ImGui::Text("Decoder       : %s",
                st.deliveringDXGI.load(std::memory_order_relaxed)
                    ? "HW / DXGI buffer"
                    : "CPU upload");
    ImGui::Text("HW-aware MFT  : %s",
                st.decoderIsHardware.load(std::memory_order_relaxed) ? "yes" : "no");

    ImGui::Text("Frames produced: %llu",
                (unsigned long long)slot.produced());
    ImGui::Text("Frames drawn   : %llu",
                (unsigned long long)slot.consumed());
    ImGui::Text("Drops (capture): %llu",
                (unsigned long long)slot.dropped());
    ImGui::Text("ReadSample err : %llu",
                (unsigned long long)st.readSampleErrors.load(std::memory_order_relaxed));

    double p50 = 0, p95 = 0, last = 0;
    app.latencyRing().compute(p50, p95, last);
    ImGui::Text("Cap->Present ms: last %.2f  p50 %.2f  p95 %.2f", last, p50, p95);
    ImGui::Text("Render FPS     : %.1f", app.renderFps());

    ImGui::Text("Tearing support: %s",
                app.tearingSupported() ? "yes" : "no");
    ImGui::Text("Backbuffer     : %ux%u",
                app.backbufferWidth(), app.backbufferHeight());

    ImGui::End();

    // ----------------- Log window -----------------
    ImGui::SetNextWindowPos(ImVec2(10, 460), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(720, 280), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Log")) {
        static bool autoScroll = true;
        static int minLevel = 0;  // 0=Trace, 1=Info, 2=Warn, 3=Error
        ImGui::Checkbox("Auto-scroll", &autoScroll);
        ImGui::SameLine();
        if (ImGui::Button("Clear")) LogBuffer::Instance().Clear();
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        const char* lvls[] = {"Trace", "Info", "Warn", "Error"};
        ImGui::SetNextItemWidth(80);
        ImGui::Combo("##lvl", &minLevel, lvls, IM_ARRAYSIZE(lvls));
        ImGui::SameLine();
        ImGui::Text("(total %llu)",
                    (unsigned long long)LogBuffer::Instance().totalEmitted());

        ImGui::Separator();
        ImGui::BeginChild("logscroll", ImVec2(0, 0), false,
                          ImGuiWindowFlags_HorizontalScrollbar);

        auto& logBuf = LogBuffer::Instance();
        const int total = static_cast<int>(logBuf.size());
        int64_t qpcOrigin = 0;
        if (total > 0) {
            LogEntry first;
            if (logBuf.At(0, first)) qpcOrigin = first.tQpc;
        }

        // ListClipper bypasses building geometry for off-screen entries —
        // huge p95 win when the log is full (256 entries).
        ImGuiListClipper clipper;
        clipper.Begin(total);
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                LogEntry e;
                if (!logBuf.At(static_cast<size_t>(i), e)) continue;
                if (static_cast<int>(e.level) < minLevel) {
                    ImGui::Dummy(ImVec2(0, ImGui::GetTextLineHeight()));
                    continue;
                }
                ImVec4 color(1, 1, 1, 1);
                switch (e.level) {
                    case LogLevel::Trace: color = ImVec4(0.55f, 0.55f, 0.55f, 1.0f); break;
                    case LogLevel::Info:  color = ImVec4(0.85f, 0.90f, 0.95f, 1.0f); break;
                    case LogLevel::Warn:  color = ImVec4(1.00f, 0.80f, 0.25f, 1.0f); break;
                    case LogLevel::Error: color = ImVec4(1.00f, 0.35f, 0.30f, 1.0f); break;
                }
                double ts = qpc_to_ms(e.tQpc - qpcOrigin);
                ImGui::PushStyleColor(ImGuiCol_Text, color);
                ImGui::Text("%8.1fms [%s] T%lu %s",
                            ts, LogLevelName(e.level),
                            (unsigned long)e.threadId, e.text.c_str());
                ImGui::PopStyleColor();
            }
        }
        clipper.End();

        if (autoScroll && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f) {
            ImGui::SetScrollHereY(1.0f);
        }
        ImGui::EndChild();
    }
    ImGui::End();
}

}  // namespace uvc
