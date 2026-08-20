# iOS 移植开发方案

## 一、架构对比

```
Windows (MSVC)                     iOS
─────────────────────────────      ──────────────────────────
Qt Quick QML → DComp Visual        Qt Quick QML → UIView 层级
D3D11 Device + scRGB SwapChain     Metal Device + CAMetalLayer
HLSL PS: YUV→BT.2020→PQ→scRGB      MSL: 同公式翻译
cuvid GPU 硬解                      VideoToolbox 硬解
QAudioSink + AudioPlayDevice       AVAudioEngine
yt-dlp (QProcess)                   服务端代理下载
```

## 二、代码复用分析 (29 个文件)

### ✅ 直接复用 (9 个)

| 文件 | 说明 |
|------|------|
| `AVPacketQueue.h` | 冲水包哨兵 + 条件变量，零依赖 |
| `AVFrameQueue.h` | 冲水帧哨兵，零依赖 |
| `AudioFrameQueue.h` | PCM 队列，零依赖 |
| `SafeQueue.h` | 泛型阻塞队列模板 |
| `MediaProtocol.h` | 二进制协议头 |
| `PlatformThread.h` | 已有 `std::thread::detach` iOS 分支 |
| `livecontroller.h/cpp` | QVideoSink 纯 Qt，跨平台 |
| `IVideoRenderer.h` | 策略模式接口，Qt 跨平台 |

### 🔄 需 iOS 替代实现 (14 个)

| 文件 | Windows 部分 | iOS 替代 |
|------|-------------|-----------|
| `VodController.h/cpp` | `#include <windows.h>`, `Sleep()`, `av_hwdevice_ctx_create(CUDA)` | `usleep()`, `VideoToolbox` 硬解, 其他解码逻辑复用 |
| `VideoRenderItem.h/cpp` | `QQuickFramebufferObject` + GLSL | Metal + MSL 渲染器, 接口复用 `IVideoRenderer` |
| `D3D11Renderer.h/cpp` | D3D11/DComp/HLSL/scRGB | 新增 `MetalRenderer` 实现 `IVideoRenderer` |
| `AudioPlayDevice.h/cpp` | `QAudioSink` (跨平台但 iOS 音频延迟高) | `AVAudioEngine` 低延迟输出 |
| `AudioPlayer.h/cpp` | SDL2 `SDL_OpenAudioDevice` | `AVAudioEngine` 替换 |
| `DownloadManager.h/cpp` | `QProcess` → yt-dlp.exe | 服务端代理 API → `QNetworkAccessManager` 下载 |
| `MediaClient.h/cpp` | `winsock2.h`, `WSAStartup`, `closesocket` | POSIX socket (已有分支) |
| `main.cpp` | `#ifdef _MSC_VER` 注册 D3D11Renderer | 只注册 MetalRenderer |

### ❌ 不可用 (6 个)

`D3D11Renderer.h/cpp`, `D3D11Test.cpp`, `D3D11VideoRenderer.h/cpp` — 全部 D3D11/DComp/DXGI 绑定。

## 三、新增文件清单

| 文件 | 说明 | 预估行数 |
|------|------|---------|
| `MetalRenderer.h/cpp` | Metal Device + MSL shader + CAMetalLayer | 400 |
| `MetalShaders.metal` | YCbCr→BT.2020→PQ EOTF→scRGB (HLSL→MSL 翻译) | 60 |
| `VTDecoder.h/cpp` | VideoToolbox HEVC 硬解封装 | 150 |
| `iOSAudioEngine.h/cpp` | AVAudioEngine 低延迟输出 | 200 |
| `ProxyDownloader.h/cpp` | 服务端代理下载 (纯 QNetworkAccessManager) | 100 |

总新增代码量: ~900 行 C++/ObjC/MSL

## 四、关键翻译对照

### HLSL → Metal Shading Language (MSL)

```hlsl
// Windows HLSL
Texture2D texY : register(t0);
SamplerState sam : register(s0);
float4 main(float4 p:SV_POSITION, float2 uv:TEXCOORD0) : SV_TARGET {
    float y = texY.Sample(sam, uv).r;
    // ... PQ EOTF ...
    return float4(lin, 1.0);
}
```

```metal
// iOS Metal (MSL)
kernel void yuvToRGB(
    texture2d<float> texY [[texture(0)]],
    texture2d<float> texU [[texture(1)]],
    texture2d<float> texV [[texture(2)]],
    sampler sam [[sampler(0)]],
    constant CB& cb [[buffer(0)]],
    texture2d<float, access::write> output [[texture(3)]],
    uint2 gid [[thread_position_in_grid]])
{
    float y = texY.sample(sam, float2(gid)).r;
    // ... 同公式 ...
    output.write(float4(lin, 1.0), gid);
}
```

### CUDA 硬解 → VideoToolbox

```cpp
// Windows
av_hwdevice_ctx_create(&hwDev, AV_HWDEVICE_TYPE_CUDA, ...);
const char* codec = "hevc_cuvid";
// iOS
av_hwdevice_ctx_create(&hwDev, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, ...);
const char* codec = "hevc_videotoolbox";
```

Shader 公式、矩阵系数、PQ EOTF 常量、CS 布局 — 全复用。

## 五、CMake/构建配置

```cmake
# ios.cmake
set(CMAKE_SYSTEM_NAME iOS)
set(CMAKE_OSX_ARCHITECTURES arm64)
set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_STYLE "Automatic")

qt_add_executable(haha_player_ios
    main_ios.cpp
    # 复用
    VodController.cpp MediaClient.cpp AudioPlayer.cpp
    AVFrameQueue.h AVPacketQueue.h SafeQueue.h
    # 新增
    MetalRenderer.cpp iOSAudioEngine.cpp VTDecoder.cpp ProxyDownloader.cpp
    MetalShaders.metal
)
target_link_libraries(haha_player_ios
    "-framework Metal" "-framework MetalKit" "-framework AVFoundation"
    "-framework VideoToolbox" "-framework CoreMedia"
    Qt::Quick Qt::Multimedia avformat avcodec avutil swscale
)
```

## 六、开发步骤

| 序号 | 任务 | 预估工时 | 依赖 |
|------|------|---------|------|
| 1 | 搭建 iOS CMake + Qt 脚手架，QML UI 跑通 | 2h | - |
| 2 | `MetalRenderer` + Metal shader 渲染测试 | 2h | 1 |
| 3 | `VodController` 移植物理 `<windows.h>` → POSIX | 1h | 1 |
| 4 | `VTDecoder` VideoToolbox 硬解集成 | 2h | 3 |
| 5 | `iOSAudioEngine` AVAudioEngine 输出 | 2h | 1 |
| 6 | `ProxyDownloader` 服务端下载替换 yt-dlp | 1h | 1 |
| 7 | 联调 + 播放测试 | 2h | 2-6 |
| 8 | 打包 IPA | 0.5h | 7 |

总估: 12.5h (1.5 个工作日)

## 七、风险点

| 风险 | 缓解 |
|------|------|
| VideoToolbox 不兼容某些 HEVC 文件 | FFmpeg 软解 fallback |
| Metal shader PQ EOTF 精度差异 | 输出 scRGB 浮点匹配 DComp 效果 |
| QML 性能 iOS vs Desktop | `import QtQuick 2.15` 保持简洁、无重叠动画 |
