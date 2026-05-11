# uvcViewer

Windows-native UVC camera viewer optimised for minimum glass-to-glass latency.

> 中文文档见 [README.zh-CN.md](README.zh-CN.md).

## Stack

- **C++20** + **CMake 3.26+** (Visual Studio 2022 / MSVC v143).
- **Windows Media Foundation** (`IMFSourceReader`, low-latency mode, shared DXGI
  device manager, async hardware MFT support).
- **Direct3D 11** flip-model swapchain with a waitable object and
  `ALLOW_TEARING`.
- **Dear ImGui** overlay (Win32 + DX11 backends).

Pulled automatically via CMake `FetchContent`:

- Dear ImGui v1.91.5.

## Capture pipelines

Per format, the data path is:

| User format         | Decoder                                        | Texture                                                  |
| ------------------- | ---------------------------------------------- | -------------------------------------------------------- |
| **MJPG** (HW on)    | Intel/AMD/NVIDIA HW JPEG MFT (async, manually driven) | `ID3D11Texture2D` NV12 from `IMFDXGIBuffer` (zero-copy) |
| **MJPG** (HW off)   | Microsoft built-in CPU JPEG MFT                | NV12 system buffer uploaded via two dynamic textures (`R8` + `R8G8`) |
| **YUY2**            | Camera passthrough                             | `G8R8_G8B8_UNORM` dynamic texture (one Map/memcpy per frame) |
| **NV12** (native)   | Camera passthrough                             | Two dynamic textures (`R8` Y + `R8G8` UV)               |

YUV → RGB conversion runs in a fullscreen-triangle pixel shader. Colour space
(BT.601 / BT.709, limited / full range) is selectable at runtime.

## Build

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
# Output:
#   build\Release\uvcViewer.exe
#   build\Release\uvcViewer.log     (created on each launch)
```

First configure needs Internet to clone ImGui. Subsequent builds are offline.

Requirements:

- Windows 10 1903+ (Windows 10 22H2 / Windows 11 tested).
- Visual Studio 2022 17.10+ with the *Desktop development with C++* workload.
- Windows SDK 10.0.22621+ (any recent SDK works).
- A UVC camera. The built-in laptop camera, common USB webcams, and most
  capture devices are UVC compliant.

The build also runs with the `Ninja` and `Visual Studio 16 2019` generators
without changes.

## Usage

### Quick start

1. Plug in your camera (or use the laptop's built-in one).
2. Launch `uvcViewer.exe`.
3. In the **uvcViewer** panel:
   1. Pick a **device** from the dropdown.
   2. Pick a **subtype** (MJPG / YUY2 / NV12) and then a **resolution** and
      **FPS**. The two latter dropdowns are filtered to what the camera
      reports for the selected subtype.
   3. Click **Apply**. Live preview starts.

### Controls panel (top-left ImGui window)

| Control                          | Notes                                                                        |
| -------------------------------- | ---------------------------------------------------------------------------- |
| Device dropdown / **Refresh**    | Re-enumerates `MFEnumDeviceSources`. Use **Refresh** after plugging a camera.|
| **Subtype / Resolution / FPS**   | Filtered against the device's native media types.                            |
| **Apply** / **Stop**             | Start/stop streaming. Re-Apply hot-switches without restarting the program.  |
| **V-Sync**                       | When on, `Present(1)` blocks for vblank.                                     |
| **Allow Tearing**                | When V-Sync is off, requests `DXGI_PRESENT_ALLOW_TEARING` for lowest latency.|
| **Color space**                  | BT.601 / BT.709 × limited / full. Most webcams = **BT.709 limited** (default).|
| **Test pattern**                 | Diagnostic: draws a UV gradient via a debug shader instead of sampling the captured frame. If the gradient renders correctly but the camera image does not, capture/upload is the issue. |
| **Use HW MJPG decoder**          | Drives a hardware JPEG MFT (Intel / AMD / NVIDIA) directly. Takes effect on next Apply. Falls back to SW automatically if the HW MFT is unavailable or rejects the request. |

### Live stats panel

- **Decoder** — `HW / DXGI buffer` means zero-copy GPU output; `CPU upload`
  means the path goes through one memcpy per plane.
- **HW-aware MFT** — whether the active decoder MFT advertises
  `MF_SA_D3D11_AWARE`.
- **Frames produced / drawn / drops** — counters from the latest-frame slot.
- **ReadSample err** — number of fatal `ReadSample` errors since stream start.
- **Cap→Present ms** — capture-timestamp to `Present()`-submitted latency:
  last value plus p50 / p95 over the most recent 240 frames.
- **Render FPS** — frames per second presented by the render thread.

### Keyboard

| Key   | Action                                                              |
| ----- | ------------------------------------------------------------------- |
| **F1**| Toggle all ImGui panels. With panels hidden, ImGui draw lists are empty — useful when benchmarking absolute minimum latency. |
| **Esc** | Close the window.                                                 |

### Log

A log file is written next to the executable on every launch:

```
build\Release\uvcViewer.log
```

It is unbuffered, so it survives crashes. Levels: `T` trace, `I` info, `W` warn,
`E` error. The same content is mirrored to `OutputDebugString` (visible in
DebugView / Visual Studio Output) and into the in-app **Log** panel (also F1
toggleable). On launch the log enumerates every MJPG → NV12 decoder MFT the
system has registered, which is handy when investigating hardware decode
behaviour.

## Low-latency techniques

| Stage             | Optimisation                                                                               |
| ----------------- | ------------------------------------------------------------------------------------------ |
| Capture API       | `MF_LOW_LATENCY = TRUE` on the source reader; no inserted video processor MFT.             |
| Decoder           | Manual hardware MFT (e.g. Intel HW M-JPEG decoder) with `MF_TRANSFORM_ASYNC_UNLOCK` + event-driven `ProcessInput` / `ProcessOutput`; `MFT_MESSAGE_SET_D3D_MANAGER` for zero-copy GPU output. |
| Buffer ownership  | Three-entry round-robin texture pool per format so the texture being sampled by render is never the one being written by capture. |
| Frame channel     | Single-slot `std::atomic<CapturedFrame*>` with drop-old semantics — never accumulate stale frames. |
| Render wake       | `MsgWaitForMultipleObjectsEx` on both the swapchain waitable AND a `newFrameEvent` fired by the capture thread on each `publish`. When VSync is off the swapchain waitable is dropped from the wait set so the loop runs strictly at capture cadence. |
| Frame retention   | The render thread retains the most recent `CapturedFrame` (`std::unique_ptr`), so it can redraw at display rate even when capture is slower (e.g. 30 fps source on a 60 Hz monitor). |
| Swapchain         | `DXGI_SWAP_EFFECT_FLIP_DISCARD` + `FRAME_LATENCY_WAITABLE_OBJECT` + `SetMaximumFrameLatency(1)` + `IDXGIDevice1::SetMaximumFrameLatency(1)`. |
| Present           | `Present(0, DXGI_PRESENT_ALLOW_TEARING)` when V-Sync is off — non-blocking, scanout begins at the next available display line. |
| YUV → RGB         | YUY2 sampled as `DXGI_FORMAT_G8R8_G8B8_UNORM` so a single texture fetch returns interpolated Y plus shared U / V; NV12 sampled as `R8_UNORM` (Y) + `R8G8_UNORM` (UV). No compute pass, just a fullscreen triangle. |
| Threading         | Capture thread on MMCSS *Capture* task at `THREAD_PRIORITY_TIME_CRITICAL` (raised only after the first frame so a misbehaving driver doesn't combine with RT scheduling); render thread at `THREAD_PRIORITY_HIGHEST`. |
| Multi-thread D3D11| `ID3D11Multithread::SetMultithreadProtected(TRUE)` so the capture thread can wrap textures while the render thread draws. |
| ImGui             | Log panel uses `ImGuiListClipper`, so only visible log rows build geometry; F1 hides all panels for benchmarking. |

## Repository layout

```
.
├─ CMakeLists.txt
├─ README.md
├─ README.zh-CN.md
├─ plans/                       Design doc(s)
└─ src/
   ├─ main.cpp                  WinMain entry point.
   ├─ app/
   │  ├─ App.h / App.cpp        Win32 window, message loop, frame orchestration.
   ├─ capture/
   │  ├─ DeviceEnumerator.*     MFEnumDeviceSources → friendly name + IMFActivate list.
   │  ├─ FormatEnumerator.*     For each device: iterate native IMFMediaType list.
   │  ├─ WmfCapture.*           SourceReader lifecycle, capture thread, async / sync dispatch.
   │  ├─ HwMjpgDecoder.*        Manual driver of a hardware MJPG decoder MFT.
   │  ├─ CapturedFrame.h        POD: texture(s), timestamps, layout.
   │  └─ FrameSlot.h            Single-slot SPSC channel with drop-old + `newFrameEvent`.
   ├─ render/
   │  ├─ D3D11Context.*         Device, swapchain, waitable handle, multithread setup.
   │  └─ Renderer.*             Inline HLSL for YUY2 / NV12 / test pattern; SRV caches; aspect-preserving viewport.
   ├─ ui/
   │  ├─ ImGuiBackend.*         Init / new-frame / render wrapper for ImGui.
   │  └─ ControlsPanel.*        Device / format / live-stats / log UI.
   └─ util/
      ├─ Hr.h                   `HR()` macro, `ComPtr` alias.
      ├─ Stopwatch.h            QPC helpers.
      ├─ Mmcss.h                RAII for `AvSetMmThreadCharacteristics`.
      └─ Log.h / Log.cpp        Thread-safe ring buffer + file/`OutputDebugString` mirror.
```

## Architecture summary

```
                +---------------------+
                |  UVC camera (USB)   |
                +---------+-----------+
                          |
                          v
                +---------------------+
                |  IMFSourceReader    |  output = MJPG passthrough (HW path)
                |  MF_LOW_LATENCY     |        or NV12 / YUY2 (SW / native)
                +---------+-----------+
                          |
        +-----------------+----------------+
        |                                  |
        v (HW path)                        v (SW / passthrough)
+-------------------+              +---------------------+
| HwMjpgDecoder     |              | Direct upload pool  |
| async event loop  |              | (3-entry round-robin|
| ProcessInput /    |              |  for YUY2 / NV12)   |
| ProcessOutput     |              +----------+----------+
| IMFDXGIBuffer     |                         |
+---------+---------+                         |
          | ID3D11Texture2D NV12              |
          v                                   v
                +----------------------------------+
                |   FrameSlot                      |
                |   std::atomic<CapturedFrame*>    |
                |   + auto-reset newFrameEvent     |
                +-----------------+----------------+
                                  |
                                  v
                +----------------------------------+
                |   Render thread (UI thread)      |
                |   MsgWaitForMultipleObjectsEx    |
                |     [newFrameEvent, swapchain]   |
                |   take latest -> retain          |
                |   PS: YUV (BT.601/709) -> RGB    |
                |   ImGui overlay                  |
                |   Present(0, ALLOW_TEARING)      |
                +----------------------------------+
```

## Troubleshooting

| Symptom                                                              | Likely cause / remedy                                                              |
| -------------------------------------------------------------------- | ---------------------------------------------------------------------------------- |
| `Source activated` takes 5–15 s.                                     | The camera is currently held by another process (Teams / Zoom / WeChat / NVIDIA Broadcast). Close it. |
| `ReadSample failed: 0x80070018 (ERROR_BAD_LENGTH)`                   | Microsoft's CPU JPEG MFT + DXGI device manager triggers this on some drivers. Already mitigated in `WmfCapture::Start`. If you still see it, untick **Use HW MJPG decoder** and retry. |
| `HwMjpgDecoder: SET_D3D_MANAGER failed (0xC00D6D77)`                 | The HW MFT is async and needs `MF_TRANSFORM_ASYNC_UNLOCK` first. Already handled — if you still see this, the MFT does not support D3D11 output; the code automatically falls back to system-memory output. |
| Window stays black except for ImGui.                                 | Enable **Test pattern**. If the UV gradient also fails to render, the renderer is broken (device-lost?). If the gradient is fine, the capture path is failing; check `Capture started` / `FIRST frame` in the log. |
| Picture is correct but flickers between video and black every frame. | Symptom of dropping the cached frame between renders. The current code retains `lastFrame_` and should not flicker; if you see this, file an issue with the log. |
| Only a horizontal band of pixels is visible, position random.        | Symptom of capture/render writing the same texture concurrently. The texture pool of 3 already avoids this; if you see it, attach the `FIRST frame` log line which reports `dstPitch` / pool slot. |
| `Cap→Present p95` much larger than p50.                              | Usually V-Sync. Untick V-Sync (Allow Tearing should already be on). With V-Sync off, expect p50 below 5 ms on a modern iGPU. |
| Colour is right but lighting looks wrong.                            | Try the other entries in the **Color space** combo. Most consumer webcams are BT.709 limited; some Logitech / older industrial cameras use BT.601 limited. |
| `Cap→Present` is fine but the screen seems delayed.                  | `Cap→Present` only measures capture-to-`Present` submission. End-to-end glass-to-glass also includes GPU scan-out (~1 vsync) and the camera's own sensor / USB latency. |

## Licence

MIT-style (no NOTICE attached in this minimal release). Dear ImGui's licence
is included in its sources under `build\_deps\imgui-src\LICENSE.txt`.
