# uvcViewer

Windows 平台的 UVC 摄像头实时预览程序，目标是把 glass-to-glass（光子 → 像素）时延压到极致。

> English documentation: [README.md](README.md).

## 技术栈

- **C++20** + **CMake 3.26+**（Visual Studio 2022 / MSVC v143）。
- **Windows Media Foundation**：`IMFSourceReader` 低时延模式、共享 DXGI 设备管理器、异步硬件 MFT。
- **Direct3D 11**：flip-model 交换链 + waitable object + `ALLOW_TEARING`。
- **Dear ImGui**：Win32 + DX11 后端。

CMake `FetchContent` 自动拉取：

- Dear ImGui v1.91.5。

## 采集路径

| 用户选择          | 解码器                                                               | 纹理                                                                               |
| ----------------- | -------------------------------------------------------------------- | ---------------------------------------------------------------------------------- |
| **MJPG**（HW 开） | Intel / AMD / NVIDIA 硬件 JPEG MFT（异步，手动驱动）                 | `ID3D11Texture2D` NV12，来源 `IMFDXGIBuffer`（GPU 零拷贝）                         |
| **MJPG**（HW 关） | 微软内置 CPU JPEG MFT                                                | NV12 系统内存 buffer，上传到两张动态纹理（`R8` Y 平面 + `R8G8` UV 平面）           |
| **YUY2**          | 摄像头透传                                                           | `G8R8_G8B8_UNORM` 动态纹理（每帧一次 Map + memcpy）                                |
| **NV12**（原生） | 摄像头透传                                                           | 两张动态纹理（`R8` Y + `R8G8` UV）                                                 |

YUV → RGB 在 fullscreen-triangle 的 pixel shader 里做。色彩空间 BT.601 / BT.709 × 限定/全范围，运行时可切。

## 构建

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
# 产物：
#   build\Release\uvcViewer.exe
#   build\Release\uvcViewer.log    （每次启动覆盖写入）
```

第一次 configure 需要联网拉 ImGui。之后离线构建。

环境要求：

- Windows 10 1903 以上（Windows 10 22H2 / Windows 11 已测）。
- Visual Studio 2022 17.10+，需勾选 *使用 C++ 的桌面开发* 工作负载。
- Windows SDK 10.0.22621+（最近的 SDK 都行）。
- 一台 UVC 摄像头。笔记本集成摄像头、常见 USB 摄像头、大多数采集卡都符合 UVC 协议。

也可以使用 `Ninja` 或 `Visual Studio 16 2019` 生成器，代码无需改动。

## 使用方式

### 快速开始

1. 接好摄像头（或使用笔记本内置摄像头）。
2. 运行 `uvcViewer.exe`。
3. 在 **uvcViewer** 控件面板中：
   1. 从 **Device** 下拉框选设备。
   2. 选 **Subtype**（MJPG / YUY2 / NV12），再选 **Resolution** 和 **FPS**。后两个下拉框会根据所选 Subtype 自动过滤摄像头实际支持的组合。
   3. 点 **Apply**，预览开始。

### 控件面板（左上 ImGui 窗口）

| 控件                          | 说明                                                                                                       |
| ----------------------------- | ---------------------------------------------------------------------------------------------------------- |
| Device 下拉 + **Refresh**     | 重新执行 `MFEnumDeviceSources`。热插摄像头后按 **Refresh**。                                                |
| **Subtype / Resolution / FPS**| 与设备的 native media type 联动过滤。                                                                       |
| **Apply** / **Stop**          | 启动 / 停止采集。Apply 即热切，不需要重启程序。                                                             |
| **V-Sync**                    | 打开后 `Present(1)` 会等到 vblank。                                                                         |
| **Allow Tearing**             | V-Sync 关时请求 `DXGI_PRESENT_ALLOW_TEARING`，时延最低。                                                    |
| **Color space**               | BT.601 / BT.709 × limited / full。绝大多数家用摄像头 = **BT.709 limited**（默认）。                          |
| **Test pattern**              | 诊断：跳过纹理采样，PS 直接输出 UV 渐变。如果渐变正常但摄像头画面异常，问题在采集/上传/采样。                |
| **Use HW MJPG decoder**       | 直接驱动硬件 JPEG MFT（Intel / AMD / NVIDIA）。下一次 Apply 时生效。硬件 MFT 不可用或拒绝调用时自动回退 SW。 |

### Live stats 面板

- **Decoder** —— `HW / DXGI buffer` 表示 GPU 零拷贝；`CPU upload` 表示走 memcpy 上传。
- **HW-aware MFT** —— 当前 decoder MFT 是否标识 `MF_SA_D3D11_AWARE`。
- **Frames produced / drawn / drops** —— FrameSlot 计数。
- **ReadSample err** —— `ReadSample` 出现致命错误的累计次数。
- **Cap→Present ms** —— 从 capture 时间戳到 `Present()` 提交的延迟：last、最近 240 帧的 p50 / p95。
- **Render FPS** —— 渲染线程的呈现帧率。

### 快捷键

| 按键   | 作用                                                                                                                 |
| ------ | -------------------------------------------------------------------------------------------------------------------- |
| **F1** | 切换所有 ImGui 面板的可见性。隐藏时 ImGui draw list 为空 —— 用于绝对最低时延的基准测试。                                |
| **Esc**| 关闭窗口。                                                                                                            |

### 日志

每次启动都会在可执行文件同目录写一份日志：

```
build\Release\uvcViewer.log
```

无缓冲，崩溃后日志依然完整。等级：`T` trace、`I` info、`W` warn、`E` error。同一份内容也输出到 `OutputDebugString`（DebugView / Visual Studio 输出窗口能看到）以及程序内的 **Log** 面板（也受 F1 控制）。启动时日志会列出系统注册的所有 MJPG → NV12 decoder MFT，排查硬解问题时很有用。

## 极致低时延的手段

| 环节            | 优化做法                                                                                                                                                                                                                            |
| --------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 采集 API        | SourceReader 上 `MF_LOW_LATENCY = TRUE`；禁止自动插入 video processor MFT。                                                                                                                                                          |
| 解码器          | 手动驱动硬件 MFT（如 Intel HW M-JPEG decoder），先 `MF_TRANSFORM_ASYNC_UNLOCK`，再走事件驱动的 `ProcessInput` / `ProcessOutput`；`MFT_MESSAGE_SET_D3D_MANAGER` 实现 GPU 零拷贝输出。                                                |
| 纹理生命周期    | 每种格式 3 张纹理轮转 pool，渲染线程当前采样的纹理永远不是采集线程正在写的那一张。                                                                                                                                                  |
| 帧通道          | 单槽 `std::atomic<CapturedFrame*>`，drop-old 语义——不会积压陈旧帧。                                                                                                                                                                |
| 渲染唤醒        | `MsgWaitForMultipleObjectsEx` 同时等 swapchain waitable + capture 线程在 publish 时 Set 的 `newFrameEvent`。VSync 关闭时不再把 waitable 加入等待集，循环严格按 capture 节奏跑。                                                      |
| 帧保留          | 渲染线程持有"最近一帧"`std::unique_ptr`，即使采集慢（30 fps），也能在显示器刷新率（60 Hz）上稳定重画，不闪烁。                                                                                                                       |
| Swapchain       | `DXGI_SWAP_EFFECT_FLIP_DISCARD` + `FRAME_LATENCY_WAITABLE_OBJECT` + `SetMaximumFrameLatency(1)` + `IDXGIDevice1::SetMaximumFrameLatency(1)`。                                                                                       |
| Present         | V-Sync 关时 `Present(0, DXGI_PRESENT_ALLOW_TEARING)`，非阻塞，扫描线在下一个可用位置直接开扫。                                                                                                                                       |
| YUV → RGB       | YUY2 用 `DXGI_FORMAT_G8R8_G8B8_UNORM` 视图采样，一次取样即得到对应像素的 Y 与共享的 U / V；NV12 用 `R8_UNORM`（Y）+ `R8G8_UNORM`（UV）两个 SRV。无 compute pass，仅一个全屏三角形。                                              |
| 线程            | 采集线程 MMCSS *Capture* 任务 + `THREAD_PRIORITY_TIME_CRITICAL`（首帧到达后再升级，避免驱动 bug 在高优先级下放大）；渲染线程 `THREAD_PRIORITY_HIGHEST`。                                                                              |
| D3D11 多线程    | `ID3D11Multithread::SetMultithreadProtected(TRUE)`，采集线程可以安全地包装纹理同时渲染线程在画。                                                                                                                                     |
| ImGui           | Log 面板用 `ImGuiListClipper`，只对可见行构 geometry；F1 隐藏所有面板做基准时无任何 ImGui 开销。                                                                                                                                     |

## 仓库结构

```
.
├─ CMakeLists.txt
├─ README.md
├─ README.zh-CN.md
├─ plans/                       设计文档
└─ src/
   ├─ main.cpp                  WinMain 入口
   ├─ app/
   │  ├─ App.h / App.cpp        Win32 窗口、消息循环、帧编排
   ├─ capture/
   │  ├─ DeviceEnumerator.*     MFEnumDeviceSources → 友好名 + IMFActivate 列表
   │  ├─ FormatEnumerator.*     枚举每个设备的所有 native IMFMediaType
   │  ├─ WmfCapture.*           SourceReader 生命周期、采集线程、async / sync 分发
   │  ├─ HwMjpgDecoder.*        硬件 MJPG decoder MFT 的手动驱动
   │  ├─ CapturedFrame.h        POD：纹理 + 时间戳 + layout
   │  └─ FrameSlot.h            单槽 SPSC 通道 + drop-old + `newFrameEvent`
   ├─ render/
   │  ├─ D3D11Context.*         Device、swapchain、waitable handle、多线程保护
   │  └─ Renderer.*             YUY2 / NV12 / 测试图案的内联 HLSL；SRV 缓存；保持宽高比的 viewport
   ├─ ui/
   │  ├─ ImGuiBackend.*         ImGui init / new-frame / render 封装
   │  └─ ControlsPanel.*        设备 / 格式 / 实时统计 / 日志面板
   └─ util/
      ├─ Hr.h                   `HR()` 宏、`ComPtr` 别名
      ├─ Stopwatch.h            QPC 包装
      ├─ Mmcss.h                `AvSetMmThreadCharacteristics` 的 RAII 句柄
      └─ Log.h / Log.cpp        线程安全的环形缓冲 + 文件 / `OutputDebugString` 镜像
```

## 数据流总览

```
                +---------------------+
                |  UVC 摄像头 (USB)   |
                +---------+-----------+
                          |
                          v
                +---------------------+
                |  IMFSourceReader    |  output = MJPG passthrough (HW 路径)
                |  MF_LOW_LATENCY     |        或 NV12 / YUY2 (SW / 原生)
                +---------+-----------+
                          |
        +-----------------+----------------+
        |                                  |
        v (HW 路径)                        v (SW / 透传)
+-------------------+              +---------------------+
| HwMjpgDecoder     |              | 直传上传池          |
| 异步事件循环      |              | (YUY2 / NV12 各 3 张|
| ProcessInput /    |              |  动态纹理 round-    |
| ProcessOutput     |              |  robin)             |
| IMFDXGIBuffer     |              +----------+----------+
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
                |   渲染线程 (= UI 线程)            |
                |   MsgWaitForMultipleObjectsEx    |
                |     [newFrameEvent, swapchain]   |
                |   take 最新帧 -> 保留            |
                |   PS: YUV (BT.601/709) -> RGB    |
                |   ImGui 叠加                     |
                |   Present(0, ALLOW_TEARING)      |
                +----------------------------------+
```

## 常见问题

| 现象                                                                | 可能原因 / 解决方法                                                                                          |
| ------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------ |
| `Source activated` 卡 5–15 秒。                                      | 摄像头被别的进程占用（Teams / Zoom / 微信 / NVIDIA Broadcast）。先关掉它们。                                  |
| `ReadSample failed: 0x80070018 (ERROR_BAD_LENGTH)`                  | 微软的 CPU JPEG MFT 加上 DXGI 设备管理器，在部分驱动上会触发该错误。`WmfCapture::Start` 已做规避。若仍出现，关掉 **Use HW MJPG decoder** 重试。 |
| `HwMjpgDecoder: SET_D3D_MANAGER failed (0xC00D6D77)`               | HW MFT 是异步的，必须先设置 `MF_TRANSFORM_ASYNC_UNLOCK`。代码已处理；若仍出现，说明该 MFT 不支持 D3D11 输出，会自动回退到系统内存输出。 |
| 整个窗口除 ImGui 外全黑。                                            | 勾上 **Test pattern**。若 UV 渐变也画不出，是渲染管线坏了（device lost?）。若渐变正常，采集环节有问题；查日志里 `Capture started` / `FIRST frame` 是否出现。 |
| 画面正确但每帧在视频和黑屏之间闪烁。                                  | 渲染端没保留上一帧的征兆。当前代码用 `lastFrame_` 持帧，不应再闪烁；若再现请连日志一起报告。                  |
| 只看到一条水平像素带，位置随机。                                      | capture 和 render 同时读写同一张纹理的征兆。3 张纹理轮转的 pool 已规避；若再现，附上 `FIRST frame` 日志行（含 `dstPitch` 与 pool slot）。 |
| `Cap→Present p95` 比 p50 大很多。                                    | 多半是 V-Sync。关掉 V-Sync（Allow Tearing 默认应是开的）。V-Sync 关闭下，现代核显的 p50 一般 < 5 ms。         |
| 颜色对但偏色或偏亮偏暗。                                              | 切换 **Color space** 下拉的其他选项。大多数家用摄像头是 BT.709 limited；部分 Logitech / 老工业相机用 BT.601 limited。 |
| `Cap→Present` 数字漂亮，但画面感觉延迟。                              | `Cap→Present` 只统计采集时间戳到 `Present()` 提交之间的部分。完整 glass-to-glass 还包含 GPU scan-out（≈ 一帧 vsync）以及摄像头本身的 sensor / USB 时延。 |

## 许可

MIT 风格许可（本次轻量发布未附 NOTICE）。Dear ImGui 的许可见 `build\_deps\imgui-src\LICENSE.txt`。
