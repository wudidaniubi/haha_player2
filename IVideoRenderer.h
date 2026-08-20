#pragma once
#include <cstdint>
#include <limits>
#include <d3d11.h>
class QQuickItem;
struct AVFrame;

enum class VideoSubmitResult : uint8_t {
    Presented,          // Frame drawn + Present() succeeded
    Accepted,           // Frame data stored, async render pending
    NotReady,           // Renderer not initialized
    UnsupportedFormat,  // Pixel format unsupported
    DeviceLost,         // D3D11 device removed or reset
    Failed              // Other error
};

// Project-level invalid PTS sentinel (equiv to FFmpeg AV_NOPTS_VALUE = INT64_MIN).
// Uses lowest() instead of min() to avoid Windows min/max macro pollution.
constexpr std::int64_t kInvalidMediaPtsUs = std::numeric_limits<std::int64_t>::lowest();

// ── ZC-1: D3D11 native frame view ──
// Non-owning — all pointers valid only during the updateFrameD3D11() call.
// Ownership contract:
//   NotReady / UnsupportedFormat / Failed / DeviceLost:
//     Renderer did not retain the frame. Caller keeps ownership.
//   Accepted / Presented:
//     Renderer MUST av_frame_clone(view.frame) if it needs the texture
//     after returning (GPU is asynchronous). Release clone on GPU completion.
#ifdef HAHA_ENABLE_D3D11_NATIVE
struct D3D11VideoFrameView {
    AVFrame*         frame{nullptr};          // caller-owned HW frame (AV_PIX_FMT_D3D11)
    ID3D11Texture2D* texture{nullptr};        // from frame->data[0]
    uint32_t         arraySlice{0};           // from (uint32_t)(intptr_t)frame->data[1]
    DXGI_FORMAT      textureFormat{DXGI_FORMAT_UNKNOWN};  // via GetDesc().Format (NV12/P010)
    int              width{0};
    int              height{0};
    int64_t          ptsUs{kInvalidMediaPtsUs};  // microseconds, kInvalidMediaPtsUs if unknown
};
#endif

class IVideoRenderer {
public:
    virtual ~IVideoRenderer() = default;

    virtual QQuickItem* item() = 0;

    // YUV420P 三平面输入（传统路径: cuvid/软解）
    virtual VideoSubmitResult updateFrame(int width, int height,
        const uint8_t* yData, const uint8_t* uData, const uint8_t* vData,
        int yStride, int uvStride) = 0;

    // NV12 半平面输入
    virtual VideoSubmitResult updateFrameNV12(int width, int height,
        const uint8_t* yData, int yStride,
        const uint8_t* uvData, int uvStride)
        { return VideoSubmitResult::UnsupportedFormat; }

#ifdef HAHA_ENABLE_D3D11_NATIVE
    // D3D11VA 零拷贝: GPU 纹理直通（ZC-1 接口，ZC-3 实现）
    virtual VideoSubmitResult updateFrameD3D11(const D3D11VideoFrameView& /*frame*/)
        { return VideoSubmitResult::UnsupportedFormat; }
#endif

    virtual void setColorMatrix(const float mat[9]) = 0;
    virtual void setBrightness(float brightness, float contrast) = 0;
    virtual void setMaxCLL(float /*maxCLL*/) {}
};
