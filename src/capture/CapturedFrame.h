#pragma once

#include <cstdint>
#include <d3d11.h>
#include <mfobjects.h>
#include "util/Hr.h"

namespace uvc {

enum class FrameLayout : uint8_t {
    YUY2,   // packed 4:2:2; texture view = R8G8_B8G8_UNORM
    NV12,   // planar 4:2:0; Y as R8_UNORM, UV as R8G8_UNORM
};

struct CapturedFrame {
    FrameLayout layout = FrameLayout::YUY2;
    uint32_t    width = 0;
    uint32_t    height = 0;

    // Display geometry hints (set from media type if present).
    uint32_t    fpsNum = 0;
    uint32_t    fpsDen = 1;

    // Wall-clock QPC at moment ReadSample returned this frame.
    int64_t     captureQpc = 0;

    // Sample timestamp from MF (in 100ns units). Useful for cross-checking.
    int64_t     sampleTimestamp100ns = 0;

    // GPU texture(s) holding the frame data.
    //   YUY2                      : `texture` is the YUY2 packed texture, `textureChroma` null.
    //   NV12 (DXGI, single tex)  : `texture` is the multi-plane NV12 texture, `textureChroma` null.
    //                              Renderer creates R8 + R8G8 SRVs on this one resource.
    //   NV12 (CPU upload)        : `texture` is a Y-plane R8 texture, `textureChroma` is the
    //                              UV-plane R8G8 texture (sized W/2 x H/2). Both shader-readable.
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11Texture2D> textureChroma;
    UINT subresourceIndex = 0;

    // For MF-supplied textures, hold the IMFSample to keep the texture valid.
    ComPtr<IMFSample> mfSample;
};

}  // namespace uvc
