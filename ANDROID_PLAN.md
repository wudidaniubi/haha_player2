# Android 移植开发方案

> 从 Windows 直接开发，无需 Mac。修正版 v2（含四大风险重新评估）

## 一、架构对比

```
Windows (MSVC)                     Android
─────────────────────────────      ─────────────────────────────
Qt Quick QML → DComp Visual        Qt Quick QML → SurfaceView
D3D11 Device + scRGB SwapChain     OpenGL ES 3.0 + EGL Surface
HLSL PS: YUV→BT.2020→PQ→scRGB      GLSL ES: 同公式翻译
cuvid GPU 硬解 + D3D11VA            MediaCodec + SurfaceTexture
QAudioSink + AudioPlayDevice       AAudio / OpenSL ES
yt-dlp (QProcess)                   服务端代理（直连 + 中继 fallback）
```

## 二、代码复用分析

### ✅ 直接复用 (9 个)

`AVPacketQueue.h` `AVFrameQueue.h` `AudioFrameQueue.h` `SafeQueue.h`
`MediaProtocol.h` `PlatformThread.h` `IVideoRenderer.h` `livecontroller.h/cpp`

### 🔄 需 Android 替代实现

| 文件 | Windows 部分 | Android 替代 |
|------|-------------|---------------|
| `VodController.h/cpp` | `<windows.h>`, `Sleep()`, `cuvid` | `usleep()`, `MediaCodec` + JNI 注入, FSM 管线全复用 |
| `VideoRenderItem.h/cpp` | `QQuickFramebufferObject` + GL_TEXTURE_2D | **不可复用** — Android 用 OES 纹理路径 |
| `D3D11Renderer.h/cpp` | D3D11/DComp/HLSL | **重写** → `GLESRenderer` (OES + EGL) |
| `AudioPlayDevice.h/cpp` | `QAudioSink` | `AAudio` 低延迟 |
| `AudioPlayer.h/cpp` | SDL2 `SDL_OpenAudioDevice` | `OpenSL ES` / `AAudio` |
| `DownloadManager.h/cpp` | `QProcess` → yt-dlp.exe | 服务端代理 API（见下） |
| `MediaClient.h/cpp` | `winsock2.h`, `WSAStartup` | POSIX socket |
| `main.cpp` | `#ifdef _MSC_VER` | `#ifndef Q_OS_ANDROID` → GLESRenderer |

### ❌ 不可用 (6 个) — Windows D3D11 专有

## 三、关键对照

### D3D11 HLSL → OpenGL ES GLSL

```hlsl
// Windows HLSL
Texture2D texY : register(t0);
SamplerState sam : register(s0);
float4 main(float4 p:SV_POSITION, float2 uv:TEXCOORD0) : SV_TARGET {
    float y = texY.Sample(sam, uv).r;
    // ... YUV→BT.2020→PQ EOTF ...
    return float4(lin, 1.0);
}
```

```glsl
// Android GLSL ES (fragment shader)
#version 300 es
#extension GL_OES_EGL_image_external : require   // OES 纹理支持
precision highp float;
uniform samplerExternalOES texY;  // ← 不是 sampler2D
in vec2 uv;
out vec4 fragColor;
void main() {
    float y = texture(texY, uv).r;
    // ... 同公式，同矩阵系数，同 PQ EOTF 常量 ...
    fragColor = vec4(lin, 1.0);
}
```

**关键差异：** 
- D3D11 `R8_UNORM` 纹理 → Android OES 纹理 (`samplerExternalOES`)
- GLSL ES 无 `mul()`，用 `*`
- 无 `float3x3` padding 问题
- Uniform 不用 `register()`，用 `glGetUniformLocation`

### GPU 硬解 cuvid → MediaCodec + SurfaceTexture

```
Windows D3D11VA 路径:
  cuvid 解码 → frame->data[0] = D3D11 纹理句柄 → 直接绑定到 HLSL t0

Android MediaCodec 路径（零拷贝）:
  MediaCodec → SurfaceTexture (GPU 内部流转)
  → updateTexImage() → OES 纹理 (GL_TEXTURE_EXTERNAL_OES)
  → GLES shader 用 samplerExternalOES 采样
  → EGL Image → FBO → 最终上屏
```

**为什么不能用 `avcodec_receive_frame → GLES 纹理上传`：**
Windows D3D11VA 输出纹理句柄；Android MediaCodec Buffer 模式输出 CPU 内存。
AVFrame → GPU 纹理上传 = VRAM→RAM→VRAM，4K 帧耗时 30ms+，卡成 PPT。

**必须用 SurfaceTexture 模式绑到 EGL Image，全程 GPU 侧流转。**

### scRGB HDR → Android HDR

`EGL_EXT_pixel_format_float` 扩展检查 + 少数设备支持。默认走 8-bit SDR + Gamma 2.4 映射（跟 MinGW Kit 一致）。

### JNI JavaVM 注入（4 行必须代码）

```cpp
// VodController.cpp — finishStartPlayVod() 开头加
#include <QtCore/private/qandroidextras_p.h>
AVBufferRef *hwDeviceCtx = nullptr;
// 必须提前注入 JavaVM，否则 av_hwdevice_ctx_create 返回 ENOSYS
JavaVM* jvm = QJniEnvironment::javaVM();
av_hwdevice_ctx_create(
    &hwDeviceCtx, AV_HWDEVICE_TYPE_MEDIACODEC,
    (void*)(intptr_t)jvm, nullptr, 0);
```

不注入 → 硬解静默失败 → 降级软解 → 4K 无法实时播放。

## 四、yt-dlp 脚本替代方案（含 CDN 防盗链修正）

**架构（双模式）：**
```
┌──────────────┐  HTTP POST            ┌──────────────────┐
│ Android 客户端 │── {url, client_ip} ──→│ Flask API          │
│              │← {video_url, need_proxy} │ yt-dlp -g 提取    │
│              │                         │                    │
│ 优先: GET video_url (直连 CDN)        │ 🟢 跨 IP 兼容      │
│ 403: GET /api/stream?url=xxx (中继)   │ 🔴 服务器带宽消耗   │
└──────────────┘                        └──────────────────┘
```

**服务端 40 行 Python：**
```python
# routes/api_proxy.py
import subprocess
from flask import Blueprint, request, jsonify, Response, stream_with_context

proxy_bp = Blueprint('proxy', __name__)

@proxy_bp.route("/api/extract", methods=["POST"])
def extract_url():
    try:
        video_url = request.json["url"]
        result = subprocess.run(
            ["yt-dlp", "-f", "bestvideo+bestaudio", "-g", video_url],
            capture_output=True, text=True, timeout=30
        )
        urls = [u.strip() for u in result.stdout.strip().split("\n") if u.strip()]
        # 标记是否需要服务器中继（B站等 CDN 绑 IP 的平台）
        need_proxy = "bilibili" in video_url
        return jsonify({
            "video_url": urls[0],
            "audio_url": urls[-1] if len(urls) > 1 else urls[0],
            "need_proxy": need_proxy
        })
    except Exception as e:
        return jsonify({"error": str(e)}), 500

@proxy_bp.route("/api/stream")
def stream_url():
    import requests
    target = request.args.get("url")
    resp = requests.get(target, stream=True)
    return Response(stream_with_context(resp.iter_content(65536)),
                    content_type=resp.headers.get("content-type"))
```

## 五、Android 生命周期管理

```
QGuiApplication::applicationStateChanged:
  Qt::ApplicationSuspended:
    → VodController.suspendPlay()
    → GLESRenderer 释放 EGL Surface + OES 纹理
    → 解码线程进入等待

  Qt::ApplicationActive:
    → GLESRenderer 重建 EGL Surface + 重建 OES 纹理
    → avcodec_flush_buffers(videoCtx) + avcodec_flush_buffers(audioCtx)
    → VodController resume
    → 从当前位置继续播放
```

不处理 → 切后台 EGL Context 被销毁 → 切回来黑屏/崩溃。

## 六、开发环境

```
Windows 11 → Qt Creator → Qt 6.10 for Android
           → Android NDK 26+ → CMake
           → OpenGL ES 3.0 + EGL + GL_OES_EGL_image_external
           → MediaCodec + SurfaceTexture (零拷贝路径)
           → ADB → 真机/MuMu 模拟器
```

## 七、新增文件

| 文件 | 说明 | 行数 |
|------|------|------|
| `GLESRenderer.h/cpp` | OES 纹理 + EGL Surface + 生命周期重建 | 450 |
| `gles_shader.frag` | GLSL ES YUV→RGB + PQ EOTF + OES 纹理 | 50 |
| `MCVideoDecoder.h/cpp` | MediaCodec + SurfaceTexture 零拷贝封装 | 150 |
| `JNIHelper.h/cpp` | JavaVM 注入 + JNI 环境管理 | 30 |
| `AAudioOutput.h/cpp` | AAudio 低延迟音频 | 150 |
| `ProxyDownloader.h/cpp` | 直连 + 中继 fallback | 100 |
| `AndroidManifest_extra.xml` | 权限/配置 | 20 |
| `LifecycleGuard.h/cpp` | EGL/解码器生命周期管理 | 60 |

总新增: ~1010 行

## 八、开发步骤（修正版）

| 序号 | 任务 | 工时 | 依赖 |
|------|------|------|------|
| 1 | 安装 Qt 6.10 for Android + NDK, 空 QML 跑通 | 1h | - |
| 2 | `GLESRenderer` + OES 纹理 + 红色清屏诊断 | 2h | 1 |
| 3 | YUV→RGB GLSL ES shader + PQ EOTF 移植 | 1h | 2 |
| 4 | `VodController` POSIX 移植 + JNI 注入硬解 | 1.5h | 1 |
| 5 | `MCVideoDecoder` MediaCodec + SurfaceTexture 零拷贝 | 2.5h | 4 |
| 6 | `AAudioOutput` 低延迟音频 | 1.5h | 1 |
| 7 | `ProxyDownloader` 直连 + 中继 fallback | 1h | — |
| 8 | `LifecycleGuard` 生命周期管理 | 1h | 2 |
| 9 | 联调 + 播放 H.265 10bit + 切后台恢复 | 2h | 2-8 |
| 10 | APK 打包 + 真机测试 | 0.5h | 9 |

总估: **14h (~2 个工作日)**

## 九、比 iOS 的优势

| | iOS | Android |
|---|-----|---------|
| 开发设备 | **必须 Mac** | Windows 直接开发 |
| GPU API | Metal (独占) | **OpenGL ES → 从现有 GLSL 升级** |
| Shader 语言 | MSL (新学) | **GLSL ES → 同公式换 samplerExternalOES** |
| 硬解架构 | VideoToolbox | MediaCodec + SurfaceTexture (零拷贝 OES) |
| HDR 输出 | 硬件支持 | EGL 浮点扩展，少数设备 |
| 下载器 | 服务端代理 | 直连 + 中继双模式 |
| 调试 | Xcode | ADB + Qt Creator，真机热插拔 |

## 十、风险清单

| 风险 | 影响 | 缓解 |
|------|------|------|
| MediaCodec 零拷贝复杂 | GLESRenderer 行数翻倍 | SurfaceTexture + OES 是 Android 官方推荐路径 |
| JNI JavaVM 注入 | 硬解静默失败 | 4 行代码，Qt 提供 `QJniEnvironment` |
| CDN IP 绑 token | 部分视频 403 | 双模式：直连优先，403→服务器中继 |
| 生命周期销毁 EGL | 切后台崩溃 | `LifecycleGuard` 接管全部重建逻辑 |
| OES 纹理不支持 R8 | shader 需要适配 | `samplerExternalOES` 返回 vec4，用 `.r` 取 Y |
