# Haha Player — 开发日志

---

## 预演：直播采编推流端 (v0.9 规划)

```
┌─────────────────────────────────────────────┐
│ 采集源层                                    │
│  Source 1: 桌面采集                          │
│    DXGI Desktop Dup → D3D11 Texture (GPU)   │
│  Source 2: 摄像头采集                        │
│    Media Foundation → NV12 / YUY2           │
│  Source 3: 图片 / 水印 / Logo                │
│    CPU Bitmap / GPU Texture                 │
├─────────────────────────────────────────────┤
│ 统一帧层 (IVideoSource 策略模式)              │
│  start() / stop() / getFrame()              │
│  统一输出: VideoFrame                       │
│    CPU: NV12/YUY2/RGB  │ GPU: ID3D11Texture2D│
│    pts                                      │
├─────────────────────────────────────────────┤
│ GPU 合成层 (D3D11 Compositor)                │
│  桌面纹理背景 + 摄像头画中画 + 水印叠加        │
│  缩放 / 裁剪 / 场景切换 / RGB→NV12           │
│  输出: 统一合成 NV12 Texture                 │
├─────────────────────────────────────────────┤
│ 预览层 (纯展示, 不参与核心合成)               │
│  QML / D3D / DComp ← 合成 Texture            │
├─────────────────────────────────────────────┤
│ 编码层                                      │
│  h264_nvenc / hevc_nvenc + AAC              │
│  输出 AVPacket                              │
├─────────────────────────────────────────────┤
│ 推流层                                      │
│  WebRTC → SRS                               │
├─────────────────────────────────────────────┤
│ 分发层                                      │
│  SRS → WebRTC / HTTP-FLV / HLS → 多端播放    │
└─────────────────────────────────────────────┘

与点播共享: D3D11 Device / IVideoRenderer策略 / FSM线程 / 队列背压 / AudioManager
新增文件: LiveCapture.cpp / LiveCompositor.cpp / LiveEncoder.cpp / LivePush.cpp (~600行)
```

## 当前架构 (v0.83)

```
策略模式 — 编译期选择渲染后端:
┌──────────────────────────────────────────────────────────────┐
│ IVideoRenderer (抽象接口)                                    │
│   updateFrame() / setColorMatrix() / setBrightness()         │
│   setMaxCLL()                                                │
│                                                              │
│  ┌──────────────────────┐   ┌──────────────────────────────┐│
│  │ VideoRenderItem      │   │ D3D11Renderer                ││
│  │ (MinGW Kit)          │   │ (MSVC Kit)                   ││
│  │ ─────────────────── │   │ ───────────────────────────── ││
│  │ Qt Quick OpenGL      │   │ DirectComposition + D3D11    ││
│  │ QQuickFramebufferObj │   │ scRGB SwapChain              ││
│  │ GLSL YUV→RGB shader  │   │ HLSL YUV→BT.2020→PQ EOTF     ││
│  │ SDR 8-bit 输出       │   │ + Reinhard 色调映射           ││
│  │ 子线程 GL 渲染       │   │ HDR 16-bit float 输出         ││
│  └──────────────────────┘   │ 子线程 D3D11 渲染             ││
│                              └──────────────────────────────┘│
└──────────────────────────────────────────────────────────────┘

4 线程管线 FSM (v0.75):
┌─────────┐  packet  ┌──────────┐  frame   ┌──────────┐  frame   ┌──────────┐
│ Demux   │ ───────→ │ V-Decode │ ───────→ │ V-Render │ ───────→ │  声卡    │
│ 线程     │          │ 线程      │          │ 线程      │          │ (独立)   │
│ ─────── │          │ ──────── │          │ ──────── │          │          │
│ av_read │          │ avcodec  │          │ PTS→diff │          │          │
│ _frame  │          │ _send/   │          │ AV 同步   │          │          │
│         │          │ _receive │          │ YUV→GPU  │          │          │
│         │          │          │          │ position │          │          │
│         │          │          │          │ Changed  │          │          │
├─────────┤  packet  ├──────────┤  PCM     ├──────────┤          │          │
│         │ ───────→ │ A-Decode │ ───────→ │ AudioPlay│          │          │
│         │          │ 线程      │          │ Device   │          │          │
│         │          │ swr_conv │          │ QIODevice│          │          │
└─────────┘          └──────────┘          └──────────┘          └──────────┘
     │                    │                     │
     ├─ EOF → 冲水包 ────→├─ 排水 → 冲水帧 ───→├─ onPlaybackEOF
     │                    │                     │
     └─ Seek → m_seekFlushing 栅栏 → 全线程暂停消费 ────────────┘
```

MinGW Kit (OpenGL SDR):
┌─────────────────────────────────────────────────────────┐
│ Qt6 OpenGL 窗口                                         │
│ ┌─────────────────────────────────────────────────────┐ │
│ │ 顶栏: 标题 + 返回按钮                   50px        │ │
│ ├─────────────────────────────────────────────────────┤ │
│ │ QQuickFramebufferObject (VideoRenderItem)           │ │
│ │   YUV 纹理 → GLSL PS → RGB → glTexImage2D           │ │
│ │   → QSGTexture → QML 场景图合成                      │ │
│ │   SDR 8-bit, 控件完美叠加                            │ │
│ ├─────────────────────────────────────────────────────┤ │
│ │ 底栏: 暂停/进度条/音量                   60px        │ │
│ └─────────────────────────────────────────────────────┘ │
└─────────────────────────────────────────────────────────┘

MSVC Kit (DComp HDR):
┌─────────────────────────────────────────────────────────┐
│ Qt6 OpenGL 窗口 (SDR UI)                                │
│ ┌─────────────────────────────────────────────────────┐ │
│ │ 顶栏: 标题 + 返回按钮              50px, SDR        │ │
│ ├─────────────────────────────────────────────────────┤ │
│ │ DComp Visual ← scRGB SwapChain (HDR 视频)           │ │
│ │ ┌───────────────────────────────────────────────┐   │ │
│ │ │ D3D11 Device → HLSL PS → YUV→BT.2020→PQ EOTF  │   │ │
│ │ │ → Reinhard lin/(lin+1) → 曝光自适应(MaxCLL)   │   │ │
│ │ │ → R16G16B16A16_FLOAT SwapChain                │   │ │
│ │ │ → DComp SetContent → DWM HDR 合成              │   │ │
│ │ └───────────────────────────────────────────────┘   │ │
│ ├─────────────────────────────────────────────────────┤ │
│ │ 底栏: 暂停/进度条/音量            60px, SDR         │ │
│ └─────────────────────────────────────────────────────┘ │
└─────────────────────────────────────────────────────────┘

解码器选择 (v0.78):
  硬解: av_hwdevice_ctx_create(CUDA) → hevc_cuvid / h264_cuvid / vp9_cuvid
  软解: avcodec_find_decoder(codec_id) → FFmpeg 内置
  AV1: 直接 libdav1d (thread_count=0 自管线程池)，跳过 CUDA 设备创建

  点播视频: FFmpeg → cuvid硬解/libdav1d软解 → IVideoRenderer (策略模式)
             ├─ MSVC: D3D11Renderer → DComp Visual + scRGB HDR
             └─ MinGW: VideoRenderItem → QQuickFramebufferObject + OpenGL SDR
  点播音频: FFmpeg → swresample → AudioManager (R128归一化+多音轨)
             → AudioPlayDevice (QIODevice) → QAudioSink → 声卡
  直播视频: FFmpeg → 软解 → SDL2 Window + SDL_Renderer (原生窗口)
  直播音频: FFmpeg → AudioPlayer (SDL2 底座) → 声卡
  网络: Qt Multimedia FFmpeg → HTTP(S) → 后端 API
```

## 技术栈

| 层 | 技术 |
|----|------|
| UI 框架 | Qt 6.10 Quick (QML) + C++17 |
| 点播渲染 (MSVC) | DirectComposition + D3D11 + scRGB HDR (R16G16B16A16_FLOAT) |
| 点播渲染 (MinGW) | Qt Quick OpenGL + QQuickFramebufferObject + GLSL YUV→RGB |
| 直播渲染 | SDL2 Window + SDL_Renderer |
| HDR 着色器 | HLSL YCbCr BT.2020 → PQ EOTF (ST.2084) → scRGB × 动态曝光 (vs_4_0 / ps_4_0) |
| HDR 曝光 | MaxCLL 自适应: 80/sqrt(MaxCLL/100) + Reinhard 色调映射 (lin/(lin+1)) |
| SDR 着色器 (MinGW) | GLSL YUV 三平面采样 → BT.709 矩阵 |
| SDR 着色器 (MSVC) | HLSL YCbCr → BT.709 矩阵 → Gamma 2.4 → scRGB 线性 |
| D3D11 管线 | ID3D11Device / ID3D11DeviceContext / SwapChain / RTV / SRV / SamplerState / InputLayout |
| OpenGL 管线 | QOpenGLFramebufferObject / QOpenGLShaderProgram / QOpenGLFunctions / glTexSubImage2D |
| DComp 管线 | IDCompositionDevice / IDCompositionVisual / IDCompositionTarget / CreateTargetForHwnd |
| DXGI 管线 | IDXGIFactory2 / IDXGISwapChain1/3/4 / SetHDRMetaData / CreateSwapChainForComposition |
| COM 管理 | Microsoft::WRL::ComPtr |
| 点播音频 | FFmpeg swresample → AudioManager (R128 归一化 + 多音轨切换) → AudioPlayDevice (QIODevice + 碎数据拼图) → QAudioSink |
| 直播音频 | FFmpeg → SDL2 AudioDevice |
| 视频解码 | FFmpeg avcodec + cuvid GPU 硬解 (HEVC/H.264/VP9, NV12直通GPU) + libdav1d 软解 (AV1) |
| 色彩转换 | FFmpeg sws_scale (SDR fallback) + HLSL/GLSL GPU 路径 |
| 容器解封装 | FFmpeg avformat (MP4/MKV/TS) |
| 网络下载 | Qt Network (QNetworkAccessManager → HTTP API + yt-dlp 视频下载) |
| 下载器 | yt-dlp (QProcess 外部进程管理) |
| JSON 解析 | Qt QJsonDocument / QJsonObject / QJsonArray |
| 线程模型 | PlatformThread (_beginthread, 避 CRT loader lock) + std::mutex + std::atomic (m_seekFlushing) + std::condition_variable |
| 图形调试 | D3D11 Debug Layer (D3D11_CREATE_DEVICE_DEBUG) + qDebug 逐级诊断 |
| 构建系统 | CMake 3.x + MSVC 2022 & MinGW 13.1 双 Kit |
| 依赖管理 | 3rdparty/ 本地预编译 (FFmpeg 7.1 / SDL2) |

---

## 产品化路线图

### P0 — 稳定性
1. **异常恢复** — 网络断开/文件损坏时 `av_read_frame` 超时重连 + 友好错误提示 UI
2. **资源泄漏检测** — 长时间播放的 VRAM/内存监控，`stopPlayVod` zombie 清理验证
3. **多视频连续播放** — `startPlayVod→stopPlayVod` 预加载下一个 `AVFormatContext`，消除切换空窗

### P1 — 体验
4. **播放列表** — 右侧可折叠列表 + 单视频结束自动播下一个
5. **记忆播放位置** — SQLite 存 `(url, position)`，续播
6. **缓冲指示** — `m_videoPacketQueue.getByteSize()` 断网检测 + spinning UI
7. **HDR 亮度滑块** — 当前 `exposure` 公式写死，不同片源差异大，用户可手动调
8. **键盘快捷键** — F 全屏 / M 静音 / 数字键跳转百分比
9. **SetHDRMetaData** — 上报 MaxCLL/MaxFALL 给显示器做原生 tone mapping（半小时可做）

### P2 — 性能
10. **硬解→GPU 零拷贝** — CUDA-D3D11 interop / D3D11VA 硬解直出纹理，跳过 `av_hwframe_transfer_data`
11. **D3D11 纹理池** — 复用纹理对象，减少每帧 Create/Destroy
12. **视频帧 prefetch** — `av_read_frame` 双缓冲预读

### P3 — 差异化
13. **字幕** — FFmpeg 提取内嵌字幕 → QML Text overlay
14. **弹幕引擎** — XML 解析 → Canvas 渲染（面向国内用户）
15. **GPU 兼容检测** — 查询 VRAM 容量 + D3D11VA 兜底 + 用户提示
16. **BT.2020 ICC 色彩管理** — lcms2 显示器色彩校准
17. **Dolby Vision Profile 5/8** — RPU 元数据解析 + PQ + IPT 色彩空间转换
18. **串流投屏** — DLNA/Chromecast

### 长期 (架构升级)
19. **Vulkan Video + DComp** — 替代 D3D11，跨平台 HDR 视频管线
20. **libplacebo 集成** — mpv 同款渲染库，内置全套色彩管理 + 色调映射 + dithering
21. **多窗口 HDR** — 同时播放多路 HDR 视频流，每个独立 DComp Visual

### 已完成的优化
| 项 | 版本 |
|----|------|
| ✅ CUDA GPU 硬解 (HEVC/H.264/VP9) | v0.65 |
| ✅ 多编码支持 (H.265/VP9/AV1 等) | v0.3 |
| ✅ GPU shader YUV→RGB | v0.68 |
| ✅ 音视频同步 + 自适应丢帧 | v0.68 |
| ✅ 本地文件打开 | v0.66 |
| ✅ yt-dlp 下载器 | v0.67 |
| ✅ 控件自动隐藏 | v0.65 |
| ✅ DComp + scRGB HDR 全链路 | v0.73 |
| ✅ 策略模式双渲染后端 (OpenGL/D3D11) | v0.70 |
| ✅ EOF 冲水帧管线 + 4 线程 FSM | v0.75 |
| ✅ Reinhard 色调映射 | v0.76 |
| ✅ SDR Gamma 2.4 回退 | v0.76 |
| ✅ MaxCLL 自适应曝光 | v0.76 |
| ✅ 窗口 SwapChain 自适应缩放 | v0.74 |
| ✅ AV1 libdav1d 软解 | v0.78 |
| ✅ AV1 关键帧扫描 + Seek 竞态修复 | v0.78 |
| ✅ 多音轨切换 + R128 归一化 | v0.77 |
| ✅ startPlayVod 去重 + stopPlayVod shared_ptr 等待 | v0.78 |
| ✅ 队列原子化 + Sleep(10)→CV 背压唤醒 | v0.78 |
| ✅ 10-bit P010 全链路 (硬解→R16_UNORM 纹理) | v0.80 |
| ✅ 倍速播放 (SoundTouch WSOLA + 路线A水位控制) | v0.79 |

---

## 版本历史

n### v0.83 — 2026-06-16 — Seek 音频裁剪 + 缓冲延迟补偿（已基本解决）

**根因：** Seek 后时钟定在 `seekTarget`(120s)，但 FFmpeg 实际跳到关键帧(118.5s)。
字节时钟从 120 起步，音频内容从 118.5 开始，1.5s 永久偏移。

**方案：裁剪 + 固定缓冲补偿**

1. **A-Decode 裁剪** — `m_audioClipping` 标志，丢弃 PTS < `seekTarget - 0.5s` 的帧，
   首帧有效帧推到队列后清标志。音频和时钟从同一位置起步。

2. **缓冲延迟补偿** — QAudioSink 写缓冲 → 喇叭实际播出有 50-200ms 延迟。
   `AudioPlayDevice::getCurrentAudioTime()` 固定减去 `m_bufferLatency`。
   值 = `bufferSize / (1.3 * 4 * sampleRate)`，主线程一次性读，线程安全。

3. **标志拆分** — `m_seekFlushing`(V-Decode 暂停) + `m_audioClipping`(A-Decode 裁剪)，
   独立管理时序。

**失败方案（已记录）：** V-Render PTS同步 / bufferSize-bytesFree动态补偿 /
BlockingQueuedConnection死锁 / 主线程提前suspend+reset

**涉及文件：** `VodController.cpp/h`, `AudioPlayDevice.cpp/h`

---
### v0.80 — 2026-06-12 — NV12/P010 硬解跳过 CPU sws_scale（CPU 轻量拆 UV）

硬解（CUDA）后帧格式为 NV12（8-bit）或 P010（10-bit），Y 平面 + UV 交错平面。
原来需要 `sws_scale` 做矩阵运算 + 范围映射转换成 YUV420P（3 独立平面，~ms 级）。
改为 CPU 端纯 memcpy 级拆交错 UV→独立 U/V 平面（~μs 级），复用已验证的 D3D11
3 纹理 YUV420P 渲染管线（shader/CB/render 完全不变）。

**尝试过的方案：**
1. GPU 零拷贝（R8G8_UNORM UV 纹理 + 2 纹理 shader + isNV12 分支）→ 绿屏
   R8G8 格式对齐/shader SRV 绑定兼容性复杂，放弃
2. D3D11_USAGE_DYNAMIC + Map/Unmap UV 纹理 → 仍绿屏
3. 最终方案：CPU 拆 UV（纯 memcpy），D3D11 侧完全不动

**最终实现：**
- `VodController::runVideoDecode`：检测 NV12/P010 格式跳过 sws_scale
- `VodController::runVideoRender`：按 format 路由 `updateFrame`/`updateFrameNV12`
- `D3D11Renderer::updateFrameNV12`：Y 去 GPU padding + UV 交错拆分，自动适配 8/10-bit
- `VideoRenderItem::updateFrameNV12`：同逻辑，OpenGL 路径

**花屏排查过程：**

| # | 现象 | 根因 | 修复 |
|---|------|------|------|
| 1 | 绿屏（无花） | R8G8 纹理 UpdateSubresource row-pitch 对齐问题 → 数据全 0 | DYNAMIC+Map/Unmap |
| 2 | 仍绿屏 | shader isNV12 分支 + null SRV 绑定 | 回退 shader 到原始 3 纹理 |
| 3 | 花屏严重 | P010(10-bit) 被当作 8-bit NV12 拆交错 → Y 拷贝少一半 + UV 字节边界全错 | yStride≥w×2 → 10-bit 模式 |
| 4 | Y plane padding | GPU linesize 对齐导致纹理 pitch 不匹配 | 逐行 memcpy 去 padding |

**涉及文件：** `IVideoRenderer.h`、`D3D11Renderer.h/cpp`、`VideoRenderItem.h/cpp`、
`VodController.cpp`

| 路径 | 之前 | 之后 |
|------|------|------|
| 硬解 8-bit | av_hwframe_transfer → sws_scale(NV12→YUV420P) → 上传3纹理 | av_hwframe_transfer → CPU拆UV → 上传3纹理 |
| 硬解 10-bit | av_hwframe_transfer → sws_scale(P010→YUV420P) → 上传3纹理 | av_hwframe_transfer → CPU拆UV(16bit) → 上传3纹理 |
| 软解→GPU | 解码→(已是YUV420P)→上传3纹理 | 不变 |

---

### v0.79 — 2026-06-12 — 倍速播放（SoundTouch WSOLA）

**新增依赖：** SoundTouch 2.3.3 (LGPL 2.1)，`3rdparty/soundtouch/`，CMake 编译 12 .cpp。

**架构：** `swr_convert` → `SoundTouch.putSamples()` → `receiveSamples()` → PCMFrame → queue。
`setSpeed()` 原子写 `m_speedPercent` + ST `clear+setTempo` + `audioQueue.clear` +
`resetAudioTime`。视频 `diff = vPts×timeBase − audioClock`（不除 spd，音频时钟自然加速）。

**涉及文件：** `VodController.h/cpp`、`VodPlayerView.qml`、`CMakeLists.txt`、`STTypes.h`（修改）、
`3rdparty/soundtouch/`（25 个源文件新增）。`AudioPlayDevice` 未修改。

---

**已解决的编译/运行时问题（按时间序）：**

| # | 问题 | 现象 | 根因 | 修复 |
|---|------|------|------|------|
| 1 | C1017 编译错误 | `STTypes.h:163 error: C1017` | MSVC `/permissive-` 下 `#if` 中未定义宏（`__SSE__` 等）不按标准求值 0 | `#if (MACRO)` → `#if defined(MACRO)` |
| 2 | C1017 再次出现 | 同上行号 | `SOUNDTOUCH_ALLOW_SSE` 在整数分支未定义，三个条件全未定义 | STTypes.h 整数分支补 `#define SOUNDTOUCH_ALLOW_SSE 1` |
| 3 | C1017 仍存在 | 同上 | `#define SOUNDTOUCH_ALLOW_SSE 1` 后 `__SSE__` 仍未定义（MSVC 不定义此宏） | 最终方案：行 165 `defined()` 保护 + 整数分支不移除 SSE（回退不必要改动） |
| 4 | C2338 static_assert | `SAMPLETYPE != int16_t` | **根因：STTypes.h 第 98 行默认 `#define SOUNDTOUCH_FLOAT_SAMPLES`**，SAMPLETYPE=float(4B)，swr 输出 int16_t(2B) → 全网电流音 | 第 97-98 行互换：注释浮点，启用 `SOUNDTOUCH_INTEGER_SAMPLES` |
| 5 | 构造时 setSetting 无效 | 1x 也电流音 | `setSetting(SEQUENCE_MS,40)` 时 `sampleRate=0` → TDStretch 参数全 0 | 移到 `finishStartPlayVod` 里 `setSampleRate(44100)` 之后调用 |
| 6 | 黑屏 | 打开视频黑屏 | QML `id: speedBtn` 在 Repeater 内重复 6 次 → QML 加载失败 | 去 id，`model: speedValues` + 直接用 `modelData` |
| 7 | 重复 id 的 QML 修复后仍可能传值异常 | 点非 1x 按钮但 `setSpeed(1)` | `modelData` 在 Qt6 Repeater 的 `onClicked` 中作用域不确定 | 待验证（日志显示后续 `setSpeed: 2` 正常收到） |
| 8 | 切速后卡死 | 屏幕冻结 | 1x 时 `useST=false` 绕过 ST，切速后 ST 缓冲空 → `drainSoundTouch` 无输出 → `m_audioQueue` 空 → `readData::pop()` 永久阻塞 | `setSpeed` 加 `m_audioQueue.clear()` + `resetAudioTime`；ST 冷启动 ~70ms 后产出 |
| 9 | 倍速不生效（等十几秒） | 日志显示 `useST` 切换但无效果 | `m_audioQueue` 积压 1MB+ 旧 1x PCM（≈6 秒），声卡需全部播完才轮到新速帧 | `setSpeed` 加 `m_audioQueue.clear()`（已修复） |
| 10 | 画面跳帧 2 分钟 + 音画不同步 | seek 后切速画面疯狂跳帧 | `setSpeed` 加了 `m_audioPacketQueue.clear()` 清音频包，视频包/帧队列未清 → 时间轴错位 → diff < -0.1 连续丢帧 | 移除 `m_audioPacketQueue.clear()`，只清 `m_audioQueue`（PCM 输出层） |

**第三轮修复（路线 A — 不清队列，自然过渡）：**

| # | 问题 | 修复 |
|---|------|------|
| C | 切速后跳帧/卡死 | `readData` 时钟从 pts×timeBase 改为字节计数 × m_speed；AudioPlayDevice 加 setSpeed |
| A | `clear()` 与 `readData` 竞态野指针 | `readData` 加 `lock_guard(m_timeMutex)` 保护 m_currentFrame；`pop()` 改 `tryPop()` 避免持锁阻塞 |
| B | ST 冷启动 70ms 静音 | `setSpeed` 预喂 4096 帧静音 |
| D | 视频过度丢帧 | `diff < -0.1` → `-(0.1×spd)` 动态阈值；Sleep max 100→80ms |
| — | `clear()` 清除带来跳帧/音画不同步 | 路线 A：不清任何队列，用 200ms 水位控制替代 |

**最终架构（v0.79 稳定版）：**

```
setSpeed:  atomic写 + ST clear+setTempo+预喂 + device.setSpeed
           不清任何队列，时钟自然过渡

readData:  lock_guard(m_timeMutex) → tryPop(非阻塞) → 字节计数 × m_speed
           每次 memcpy 后 m_currentAudioTime += (bytes/4/44100)×m_speed

runAudioDecode: 水位控制 MAX_AUDIO_QUEUE_BYTES=200ms → Sleep(5) 节流
                切速后最多 200ms 旧速惯性

视频同步:  diff = vPts×timeBase − audioClock (不除spd，时钟已自然加速)
           丢帧阈值 -(0.1×spd)，Sleep max 80ms
```

**涉及文件（最终）：** `VodController.h/cpp`、`AudioPlayDevice.h/cpp`、`AudioFrameQueue.h`、
`CMakeLists.txt`、`VodPlayerView.qml`、`3rdparty/soundtouch/`、`STTypes.h`（修改采样类型）

---

### v0.78 — 2026-06-11 — AV1 解码根治 + Seek 竞态修复 + 代码审查 6 项修复

**本轮 6 项修复总览：** AV1 显式 libdav1d + m_seekFlushing 竞态栅栏 + Seek 顺序/关键帧扫描
+ 时间戳三级 fallback + Sleep 消除（200ms/100ms/10ms 三档全部消灭）+ 队列原子化 + 死代码清理

**AV1 解码器显式选择：** `avcodec_find_decoder()` 在某些 FFmpeg 构建下默认返回
`av1_cuvid`（而非 libdav1d），导致 `Invalid pkt_timebase` 和 OBU 解析错误。
现在 AV1 单独分支：直接 `avcodec_find_decoder_by_name("libdav1d")`，`thread_count=0`
让 dav1d 自管线程池。跳过整个 CUDA HW 设备创建，`m_isAV1` 标记驱动后续行为。

**Seek 竞态修复 m_seekFlushing：** `avcodec_flush_buffers` 只在 demux 线程拿锁执行，
但解码线程在锁外无锁 pop 队列，刚 flush 完下一秒旧包可能已被 pop。新增
`m_seekFlushing` 原子标记——seek 前排他置位 + Sleep(30ms) 等解码线程进入休眠循环，
seek 完成后才释放标记。`runVideoDecode` 循环条件增加 `m_seekFlushing` 检查。

**Seek flush 顺序修正：** flush decoder → 清队列 → 重置时钟 → `avformat_seek_file`。
时钟在 `av_read_frame` 之前重置，避免扫描途中音频包污染 `m_currentAudioTime`。

**AV1 冷启动关键帧对齐：** `runDemux` 线程入口处丢弃开头的非关键帧包，找到第一个
keyframe 才入队。消除播放开始时连续 46 条 `Error parsing OBU data`。

**AV1 Seek 关键帧扫描：** seek 后从新位置向前扫描，丢弃非关键帧视频包和音频包，
只推入第一个关键帧到视频队列。上限 300 包防死循环。后续 demux 循环正常接续。

**时间戳三级 fallback + NOPTS 防御：** `best_effort_timestamp → pts → pkt_dts`，
三级全 `AV_NOPTS_VALUE` 时直接渲染上屏跳过同步逻辑，不用 0 或 INT64_MIN 污染 diff。

**lastReportedSecond 去 static：** `static int lastReportedSecond` 在多实例间共享状态，
改为 `m_lastReportedSecond` 成员变量，每实例独立追踪进度上报。

**startPlayVod 去重：** `reset()` 重复执行两次 + lambda 内又 `clear()`，`m_isAbortRequest`
赋值两次。合并为一次 `reset()`。

**stopPlayVod 工作线程等待改为 shared_ptr 引用计数：** 原 `Sleep(200)` 是竞态条件——
网络流慢时 demux 卡在 `av_read_frame` 超过 200ms，fmtCtx 已被 zombie 释放导致
use-after-free。改为 `shared_ptr<atomic<bool>>` 存活标志：四个工作线程 lambda 各持
一份引用，zombie 捕获最后一份后用 `while (use_count() > 1) Sleep(10)` 等待所有工作
线程 lambda 析构完毕，再安全释放 FFmpeg 资源。

**m_isHdr 重复赋值死代码删除：** 同一表达式连续赋值两次，第一行被立即覆盖。删掉重复行。

**switchAudioTrack 后台化：** 主线程 `Sleep(100)` 阻塞 Qt 事件循环导致 UI 卡顿 100ms。
切轨时仅更新流索引 + abort 队列（微秒级），codec 释放/重建/swr 初始化全部移至
`launchThread` 后台执行。`m_audioDecodeMutex` 保证旧解码线程和后台清理不竞态。

**m_totalByteSize → std::atomic<int>：** AVPacketQueue 和 AudioFrameQueue 的
`m_totalByteSize` 在 `clear()` 中虽然持锁写入，但 `getByteSize()` 也在锁内读取，
高频调用下锁争抢浪费。改为 `std::atomic<int>` +
`memory_order_relaxed`，`getByteSize()` 免锁 `.load()`，音频线程 `bytesAvailable()`
不再与 `pop()` 争锁。

**Sleep(10) 轮询 → CV 背压唤醒：** `runDemux` 和 `runVideoDecode` 在队列满时每 10ms
唤醒一次但不做任何工作，低功耗设备上持续占用 CPU。AVPacketQueue / AVFrameQueue 新增
`m_condNotFull` + `waitUntilBelow()`——消费者 `pop()` 后 `notify_one` 唤醒生产者，
`abort()`/`clear()` 双向 `notify_all`。暂停/flush 状态保留短 Sleep（无对应 CV）。

---

### v0.82 — 2026-06-16 — D3D11VA 硬解 + 零拷贝攻关

**D3D11VA 激活：** 换用 BtbN full-build FFmpeg，`AV_HWDEVICE_TYPE_D3D11VA` 设备自建。
解码格式 `AV_PIX_FMT_D3D11`，GPU→CPU transfer 后走 sws_scale→YUV420P→D3D11 上传。
省去 cuvid 的 NVIDIA 驱动依赖，任何支持 DXVA 的 GPU 均可硬解。

**NV12/P010 双纹理 PS：** 零拷贝 shader 已写好（`g_psNV12`，Y+UV 双纹理采样），
`updateFrameNative` 接口就绪，等待设备注入激活。

**零拷贝受阻根因：** FFmpeg `hwd3d11va.c` 中 `d3d11va_device_create` 强制
`D3D11CreateDevice(nullptr, ...)` 自建设备，无公开 API 注入外部 `ID3D11Device*`。
尝试了 5 种方案：
| 方案 | 方法 | 结果 |
|------|------|------|
| 后注入 (post-init) | `av_hwdevice_ctx_create` → 替换 device 四元组 | 帧池在旧设备上，崩溃 |
| 预注入 (pre-init) | `av_hwdevice_ctx_alloc` → 填字段 → 跳过 init | internal 未初始化，崩溃 |
| get_format 回调 | 回调中创建 hwDev → 注入 device | `av_hwdevice_ctx_init` 仍自建新设备覆盖 |
| OpenSharedResource | 帧级手柄共享 | FFmpeg 纹理无 `SHARED` 标志 |
| 交换链反转 | DComp 用 FFmpeg 设备 | 架构需大改 |

**结论：** 零拷贝需 FFmpeg 源码级修改（给 `d3d11va_device_create` 加 `custom_device` 路径）
或换用 Media Foundation 原生解码。当前 D3D11VA + transfer 路径稳定可用。

**涉及文件：** `D3D11Renderer.cpp/h` (NV12 PS), `VodController.cpp` (D3D11VA 选择),
`IVideoRenderer.h` (updateFrameNative/device 接口)

---

### v0.77 — 2026-06-10 — 多音轨 + R128 + AudioManager + AV1 修复

**多音轨切换：** 扫描容器所有音频流 → QML ComboBox 显示语言-编解码 → switchAudioTrack()
干净切换，音画同步不变。

**EBU R128 音量归一化：** 帧级 RMS 平滑增益 → 目标 -20dBFS。切视频自动重调，2 秒稳定。
`AudioManager::applyGain()` 独立实现。

**AudioManager 重构：** 从 VodController 拆出音频管理模块（扫描/切换/R128），架构从单体 → MVVM+组件化。

**AV1 兼容性：** RTX 3060 (Ampere) 无 NVDEC AV1 引擎，`av1_cuvid` 禁用于非 Ada Lovelace GPU。
软解走 libdav1d。部分 AV1 文件 OBU 损坏导致 seek 失败（文件本身问题）。

**Seek 修复：** `totalDuration=0` 防夹回 0；flush_buffers 先于 queue.clear 避 stale 帧污染。
**10-bit 纹理：** R16_UNORM 代码就绪，P010 直通待后续。

---

### v0.76 — 2026-06-09 — HDR 渲染完善（Reinhard + SDR Gamma + 曝光自适应）

**P0 曝光自适应：** `exposure = 25.0` 硬编码，不同 HDR 视频 MaxCLL 差异巨大（400~4000 nit），
固定曝光导致高亮度内容过曝、低亮度内容偏暗。

**方案：** 从 FFmpeg `AVCodecParameters->coded_side_data` 读取 `AV_PKT_DATA_CONTENT_LIGHT_LEVEL`，
提取 MaxCLL (uint16 前 2 字节)，动态计算：
```
exposure = 80 / sqrt(MaxCLL / 100)
```
- MaxCLL=400 → exposure≈40 (提亮暗内容)
- MaxCLL=1000 → exposure≈25 (跟硬编码一致)
- MaxCLL=4000 → exposure≈12.6 (压暗避过曝)

**改动：**
- `IVideoRenderer::setMaxCLL()` 虚函数默认空实现
- `VodController::finishStartPlayVod()` 读 codecpar side data → 传递 MaxCLL
- `D3D11Renderer::setMaxCLL()` 存储 → `render()` 计算曝光
- `VideoRenderItem` 继承默认空实现，无影响

**涉及文件：** `IVideoRenderer.h`, `VodController.cpp`, `D3D11Renderer.h/cpp`

---

### v0.75 — 2026-06-09 — EOF 冲洗帧管线 + 队列 FSM

**问题：** 播放到结尾卡死崩溃、Seek 后卡死、重新打开视频无画面。

**根因：**
1. Demux 遇 EOF 后无退出机制，循环空转
2. Seek 时 `queue.clear()` 不唤醒条件变量 → 等待线程阻塞
3. 重启播放时队列 `abort` 标志未重置 → 新线程 `pop()` 立即返回 null 退出
4. 音频解码线程收到哨兵包 (0x1) 直接传给 `avcodec_send_packet` 崩溃

**方案：冲水包排水管线 + 4 线程 FSM**
```
Demux EOF → push 冲水包 (s_flushPktMarker) → 休眠等待 Seek/Stop
Decode   → 收到冲水包 → drain 解码器 → push 冲水帧 (s_flushFrMarker)
Render   → 收到冲水帧 → onPlaybackEOF (暂停态) → 画面定格
Seek     → Demux 唤醒 → 复位标志 → 继续读取
Stop     → abort 队列 → 所有线程条件变量唤醒 → 安全退出
```

**队列修复：** `clear()` 加 `m_cond.notify_all()`；哨兵标记跳过 `av_packet_free`；
`startPlayVod` 中 `queue.reset()` 清除上次 abort。

**涉及文件：** `VodController.cpp/h`, `AVPacketQueue.h`, `AVFrameQueue.h`

---

### v0.74 — 2026-06-08 — CB 对齐修复 + DComp 方案选型总结

**为什么最终选了 DirectComposition：**

v0.70-v0.72 期间尝试了 5 种 Qt Quick D3D11 集成方案全部失败后，
切换到「Qt 只管 UI、D3D11 独立管视频」的分离架构。但子 HWND 方案有两个硬伤：
1. 原生 HWND 永远在 QML 之上，控件无法叠加（只能回避，做分离式布局）
2. scRGB FLOAT SwapChain 在子 HWND 中黑屏——DWM 无法对 SDR 父窗口中的子窗口做 HDR 合成

DirectComposition 从 DWM 合成层解决问题：
- DComp Visual 和 Qt OpenGL 窗口在 DWM 中各自独立合成，不互斥
- scRGB 浮点 SwapChain 经 `CreateSwapChainForComposition` + `SetContent` 挂到 Visual 树
- DWM 自动为两个区域分别做色彩空间映射（SDR UI + HDR 视频）
- 不存在子窗口的 Z-order 问题，Visual 可以在窗口任意位置

这个方案是 Edge 浏览器、mpv (libplacebo DComp 后端)、Windows 视频播放器选用的官方架构。

**CB 对齐修复：** `float4 mCol0/mCol1/mCol2` 替代 `float3x3 m` 消除 HLSL CB 列 padding 歧义。
PS 用 `dot(yuv, mCol0.xyz)` 做矩阵乘法，C++ 端用 `float[16]` 显式填充。
CB 动态曝光可用，颜色正确。

---

### v0.73 — 2026-06-08 — DirectComposition + scRGB HDR 全链路跑通

**突破：** 用 DirectComposition 官方 API 完全替代子 HWND 方案。

**架构：**
```
Qt OpenGL HWND → DComp Target
  └─ Visual → SetContent(scRGB SwapChain R16G16B16A16_FLOAT)
  └─ DWM: SDR UI + HDR 视频 → 分别色彩空间合成 → 显示器
PS: YCbCr→BT.2020→PQ EOTF→×25→scRGB 线性浮点
```

**7 个踩坑：**
1. `CreateSwapChainForComposition` 只支持 `FLIP_SEQUENTIAL`
2. `CreateTargetForHwnd` 用 `FALSE` (非顶层)
3. QML 视频区 Rectangle `color: transparent` 让 DComp 穿透
4. HLSL `float3x3` CB 列 padding 与 C++ struct 不对齐 → `exposure=0` → 黑屏，改用 PS 硬编码矩阵绕过
5. CB `ByteWidth` 必须 16 倍数，8 → 崩溃
6. scRGB 绿色诊断 → DComp 通路确认，逐步加回管线
7. PS `linear` 关键字保留字 → 改名 `lin`

---

### v0.72 — 2026-06-08 — HDR10 PQ 直通管线跑通 + BT.2020 矩阵修复

**突破：** R10G10B10A2_UNORM HDR10 SwapChain + BT.2020 色彩矩阵 + HDR 元数据管线。

**修复内容：**
- SwapChain: `R8G8B8A8_UNORM` → `R10G10B10A2_UNORM` (10-bit HDR10), scRGB 浮点黑屏暂搁置
- `SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10)` 注入 BT.2020 + 1000nit + D65
- 检测 `m_bright>0.01` 自动切 BT.2020 矩阵: Y=1.164y, Cr→R=1.4746, Cb→B=1.8814
- HDR10 PS 输出 PQ 值直通 DWM → 显示器硬件 EOTF

---

### v0.71 — 2026-06-08 — D3D11 子窗口方案跑通 + YUV→RGB

**7 个阻碍与克服：**

| 阻碍 | 根因 | 解决 |
|------|------|------|
| 线程抢跑崩溃 | `bool m_ready` 无同步 | `std::atomic<bool>` acquire/release |
| UI 阻塞白屏 | `D3D11CreateDevice` 同步耗时 | `QTimer::singleShot(100ms)` 延迟初始化 |
| GPU 串行死锁 | Qt ANGLE 隐藏 D3D11 设备 | 强制桌面 OpenGL: `QT_OPENGL=desktop` + `CompatibilityProfile` |
| CB 创建失败 | ByteWidth=52 非 16 倍数 | 补齐至 64 字节 |
| HLSL float3x3 padding | 列间 16 字节隐式填充 | C++ `float m[3][4]` 匹配 |
| 音量控件被盖 | 子 HWND Z-order 无敌 | 布局改上下分离式 |
| PQ 偏暗 | PQ 值未做 EOTF | 后续迭代 |

---

### v0.70 — 2026-06-08 — 5 种 D3D11 集成方案全试

| 方案 | 结果 | 致命阻碍 |
|------|------|----------|
| QSGRenderNode 共享纹理 | 卡死 | 双设备 GPU 串行 |
| 独立子 HWND + SwapChain | 阻塞 | 渲染线程无消息泵 |
| 主线程设备 + 渲染线程 Draw | 阻塞 | ANGLE D3D11 设备与自建设备互斥 |
| 共用 Qt 设备 | 状态污染 | ImmediateContext 无隔离 |
| CPU 回读 | GUI 冻结 | 4K Map 30-50ms |

**D3D11Test 独立验证全通过：** Device → Shader → RTV 清屏 → 纹理全链路 → 绿色 OK

---

### v0.70 (续) — 原始 D3D11 集成完整记录

以下为原始详细记录，保留所有踩坑细节以防止知识丢失。

---
## v0.2 — 2026-06-04

### 问题 1：切换视频时主线程阻塞 6-7 秒

**根因：** Windows MSVC CRT 的 `std::thread` 在 `detach()` 后，线程退出时 `_endthreadex` 会获取 loader lock 遍历 TLS 析构回调。若主线程同时在执行 `LoadLibrary`/`FreeLibrary`（Qt 事件循环中常见），两者争抢 loader lock 导致死锁，7 秒超时。

**修复：** 新增 `PlatformThread.h` 跨平台线程封装，Windows 下使用 `_beginthread` 绕过 CRT loader lock，Linux/macOS 下使用 `std::thread::detach()`（无此问题）。编译期通过 `#ifdef _WIN32` 自动选择。

### 问题 2：工作线程 pop() 无 abort 机制导致退出延迟

**根因：** AVPacketQueue / AVFrameQueue / AudioFrameQueue 的 `pop()` 在队列空时通过 `Sleep(5)` 轮询，无法感知停止信号，最长需等 100ms 才能退出。

**修复：** 三个队列类统一改造：
- `pop()` 改为 `condition_variable` 阻塞等待，新增 `abort()` 方法瞬间唤醒所有等待线程
- 新增 `reset()` 方法清除 abort 标志，供下次播放复用
- `stopPlayVod()` 中调用 `queue.abort()` × 4，所有工作线程微秒级退出

### 涉及文件

| 文件 | 变更 |
|------|------|
| `PlatformThread.h` | 新增：跨平台 fire-and-forget 线程封装 |
| `AVPacketQueue.h` | 改：阻塞式 pop() + abort() + reset() |
| `AVFrameQueue.h` | 改：阻塞式 pop() + abort() + reset() |
| `AudioFrameQueue.h` | 改：阻塞式 pop() + abort() + reset() |
| `VodController.h` | 改：移除 std::thread 成员变量 |
| `VodController.cpp` | 改：launchThread() 统一替换，清理僵尸 InitTaskArgs |

## v0.3 — 2026-06-04

### VOD 点播路径支持多编码格式（H.265/HEVC、VP9、AV1 等）

**问题：** 原渲染线程写死仅接受 `AV_PIX_FMT_YUV420P`，H.265 10-bit 输出 `YUV420P10LE`、VP9 可输出 `YUV422P`/`YUV444P` 等格式直接被丢弃，即使解码器能正常解码也无法渲染。

**修复：** 在视频解码初始化时，若检测到源的像素格式不是 YUV420P，自动创建一个 `SwsContext` 转换器（`finishStartPlayVod`）。渲染线程中新增第三条路径：非 YUV420P 帧通过 `sws_scale` 统一转为 YUV420P 后再送 OpenGL 渲染。

**解码器无需改动：** VodController 原本就使用 `avcodec_find_decoder(videoPar->codec_id)` 动态匹配解码器，FFmpeg 内置的 H.265、VP9、AV1、MPEG-4、VP8 等均可自动识别并解码。

**兼容性：** YUV420P 且 linesize 对齐的帧直接透传（零开销热路径），格式转换仅在必要时触发。

### 涉及文件

| 文件 | 变更 |
|------|------|
| `VodController.h` | 改：新增 `#include <libswscale/swscale.h>` 和 `SwsContext* m_swsCtx` 成员 |
| `VodController.cpp` | 改：`finishStartPlayVod` 中按需创建 SwsContext；`runVideoRender` 中新增 sws_scale 转换路径；`stopPlayVod` 僵尸清理中加入 SwsContext 释放 |

## v0.4 — 2026-06-04

### 渲染管线重构：YUV420P → RGB24 统一转换

**问题：** YUV420P 直通路径 + sws_scale 转换路径双轨维护复杂，shader 中 BT.601/BT.709 矩阵硬编码无法动态适配源视频色空间，画面始终发灰。

**修复：** 所有视频统一走 sws_scale YUV→RGB24 转换，OpenGL 纹理从 3×`GL_RED` 简化为 1×`GL_RGB`，shader 退化为纯透传。色空间由 `sws_setColorspaceDetails` 根据解码器检测到的 `colorspace` 和 `color_range` 元数据自动选择 BT.709/BT.601 系数，输出 full range RGB。

**代价：** 1080P 每帧带宽从 ~3MB → ~6MB，纹理上传量翻倍。色彩准确性优先，后续可优化回 YUV 路径。

### 修复：不暂停直接退出视频崩溃

**根因：** 退出时主线程调用 `suspendPlay()` 将 `m_renderItem` 置为 `nullptr`，渲染线程的 `if (m_renderItem && m_swsCtx)` 检查通过后执行耗时较长的 `sws_scale` 转换（RGB24 下尤甚），转换完成后 `m_renderItem->updateVideoFrame()` 访问已置空的指针 → 野指针崩溃。

**修复：**
- 渲染线程每帧循环开头捕获 `m_renderItem` 和 `m_swsCtx` 的本地副本，循环内使用副本
- `stopPlayVod()` 的 zombie 清理线程先 `Sleep(200)` 等待工作线程退出，再执行 `avio_closep`/`avcodec_flush_buffers`（之前立即关闭 IO 导致 demux 线程在 `av_read_frame` 中使用已关闭的上下文）

### UI 改版：二次元风格主页

- 深紫暗色背景 + 粉/蓝装饰光晕
- 头部樱花粉渐变导航栏 + ✨ Logo
- 分类按钮改为药丸形，选中粉红高亮
- 视频卡片紫蓝渐变封面 + 悬停放大动效
- 新增 `onCategoriesReady` 信号处理，动态填充分类导航

### 涉及文件

| 文件 | 变更 |
|------|------|
| `VideoRenderItem.h` | 改：接口从 YUV 三通道 → RGB 单通道 |
| `VideoRenderItem.cpp` | 改：shader 纯透传；3 纹理 → 1 纹理；新增 `glPixelStorei(GL_UNPACK_ALIGNMENT, 1)` |
| `VodController.h` | 改：新增 `SwsContext* m_swsCtx` |
| `VodController.cpp` | 改：统一 sws_scale→RGB24；`sws_setColorspaceDetails` 自动色空间；渲染线程竞态修复；zombie 清理时序修复 |
| `VodHomeView.qml` | 改：二次元风格重设计；新增分类数据监听 |
| `VodPlayerView.qml` | 改：返回按钮退出时序优化 |

## v0.5 — 2026-06-05

### HDR 视频画面发灰问题（已诊断，临时补偿）

**现象：** HDR10 (SMPTE2084/PQ)、HLG 视频播放时画面暗沉发灰，与系统播放器、夸克等对比差异极大。

**根因诊断：**

HDR 视频使用 PQ 传输函数（SMPTE ST 2084），像素值编码的是 0-10000 nits 的绝对亮度，不是普通 SDR 的 gamma 编码。直接当 SDR 显示会导致：
- 暗部值被 PQ 曲线压缩 → 发灰
- 中间调也不在 sRGB gamma 空间 → 整体偏暗

系统播放器通过 Windows Media Foundation/DXVA 管线，显卡驱动原生支持 HDR→SDR 色调映射。我们的 FFmpeg sws_scale 只做 YUV→RGB 矩阵转换，不处理传输函数。

**尝试过的方案：**

| 方案 | 结果 |
|------|------|
| OpenGL shader inverse PQ | 失败 — sws_scale 已降到 8-bit，精度不够 |
| FFmpeg `colorspace` filter | 失败 — 参数格式不兼容 (EINVAL) |
| FFmpeg `tonemap` + `format` filter | 失败 — tonemap 输出浮点 GBRP 格式不兼容 |
| `sws_setColorspaceDetails` 亮度补偿 | 临时可用，但不精确 |

**最终方案：** 发现当前 FFmpeg 编译时已带 `--enable-libplacebo`，使用 `libplacebo` filter 一步完成 PQ BT.2020→BT.709 gamma 的完整映射。filter 链：`buffer → libplacebo → buffersink`。

### 当前渲染链路（最终版）

```
SDR 视频: 解封装 → 解码 ──→ sws_scale YUV→RGB24 ──→ GL_RGB8 纹理 → shader 透传 → Qt Quick
                                    ↑ sws_setColorspaceDetails 自动色空间

HDR 视频: 解封装 → 解码 → libplacebo filter → sws_scale → GL_RGB8 纹理 → shader 透传 → Qt Quick
                           (PQ→BT.709 gamma)     ↑ sws_setColorspaceDetails
```

### 涉及文件

| 文件 | 变更 |
|------|------|
| `VodController.cpp` | 改：HDR 检测 (`color_trc`) + `sws_setColorspaceDetails` 亮度/对比度补偿；移除 tonemap/colorspace filter 实验代码 |
| `VodController.h` | 改：新增 `m_isHdr` 标记；新增 libavfilter 头文件引用 |
| `CMakeLists.txt` | 改：链接 `avfilter`（虽然后续没用到，保留以备后续 HDR 方案） |

## v0.51 — 2026-06-05

### 修复：HDR 视频 seek 后画面发灰

**根因：** seek 时 demux 线程 flush 了解码器并清空队列，但没有 flush libplacebo filter graph。seek 前的旧帧残留在 filter 内，seek 后的新帧跟旧帧混合导致 HDR 映射错乱。

**修复：** demux seek 后设 `m_needFlushFilter` 原子标记，解码线程在收到 seek 后第一个新包前，向 buffersrc 发送 NULL frame（EOF 信号）flush 整个 filter graph，并排空 buffersink 中的残余帧。

### 涉及文件

| 文件 | 变更 |
|------|------|
| `VodController.h` | 改：新增 `m_needFlushFilter` 原子标记 |
| `VodController.cpp` | 改：demux seek 后设标记；解码线程检测标记并 flush filter graph |

## v0.65 — 2026-06-05

### NVIDIA CUVID GPU 硬解

**新增：** RTX 3060 CUDA 硬件解码支持。`finishStartPlayVod` 中检测 `AV_HWDEVICE_TYPE_CUDA`，匹配 `hevc_cuvid`/`h264_cuvid`/`vp9_cuvid`/`av1_cuvid` 等硬解器，失败自动降级软解。解码帧经 `av_hwframe_transfer_data` 回传 CPU 后送入渲染管线。

### 渲染管线简化：移除 libplacebo filter

libplacebo 使用 Vulkan 后端与 OpenGL 上下文争抢 GPU 显存，4K HDR 帧处理时 RTX 3060 VRAM 耗尽导致崩溃。撤掉 `buffer→libplacebo→buffersink` filter 链路，HDR 色调映射退回到 `sws_setColorspaceDetails` 亮度/对比度补偿方案。

### 当前双路渲染流程

```
软解路径: 解码(FFmpeg软解) → YUV帧 → 队列 → sws_scale YUV→RGB24 → OpenGL上屏
                                            ↑ sws_setColorspaceDetails(HDR亮度补偿)

硬解路径: 解码(CUDA GPU) → av_hwframe_transfer_data → P010帧 → 队列 → sws_scale → OpenGL上屏
                                                保留PTS                 ↑ 自适应格式转换
```

### CUDA 硬解遇到的问题

| 问题 | 根因 | 状态 |
|------|------|------|
| 画面黑白/泛绿+重影 | 中间 NV12→YUV420P 转换 stride 对齐错乱 | 已修复：去掉中间转换，渲染线程 sws_getCachedContext 自适应 |
| 音画不同步 | `av_hwframe_transfer_data` 不传 PTS 元数据 | 已修复：传输前保存 PTS，传输后写回 |
| GPU 显存耗尽崩溃 | libplacebo(Vulkan) + OpenGL 争抢 VRAM | 已修复：撤掉 libplacebo |
| HDR 检测失败 | CUDA 解码器不填 codec context 色空间字段 | 已修复：改读流参数 `videoPar→color_trc` |

### 播放器控件自动隐藏

- 鼠标移动/点击画面显示控件，3 秒无操作淡出
- 顶部导航栏、底部进度条、右侧音量条统一动画
- 空格键随时暂停/继续
- 暂停图标始终可见

### 涉及文件

| 文件 | 变更 |
|------|------|
| `VodController.cpp` | 新增 CUDA 硬解检测与回传；PTS 保存恢复；移除 libplacebo filter 链路；流参数读色空间 |
| `VodController.h` | 新增 `#include <libavutil/hwcontext.h>` |
| `VodPlayerView.qml` | 新增控件自动隐藏/显示动画；空格暂停快捷键 |

## v0.66 — 2026-06-05

### 本地文件打开

**新增：** 主页头部添加「📂 本地文件」按钮，调用系统文件选择器选择本地视频文件（mp4/mkv/avi/mov/flv/wmv/webm），选中后直接推送到播放页。底层 `avformat_open_input` 原生支持本地路径，无需额外适配。

### 涉及文件

| 文件 | 变更 |
|------|------|
| `VodHomeView.qml` | 新增 `FileDialog` 文件选择器 + 本地文件按钮 |

## 待开发 — yt-dlp 内嵌下载器（设计规划）

### 方案概述

利用已有的 `yt-dlp.exe` + B站 `cookies.txt`，在播放器内集成视频下载功能。用户粘贴 B站 URL，后台调 yt-dlp 下载，完成后自动播放。

### 架构

```
UI: 下载浮窗 (QML) → 输入URL → 点击下载
        ↓
C++: DownloadManager (QObject) → QProcess 调 yt-dlp.exe
        ↓
UI: 进度条实时更新 ← 解析 yt-dlp 标准输出的 [download] XX%
        ↓
下载完成 → VodController.startPlayVod(本地路径) → 自动播放
```

### 文件规划

| 文件 | 内容 | 预估行数 |
|------|------|------|
| `DownloadPane.qml` | 下载浮窗：URL 输入框、下载按钮、进度条、下载列表 | ~80 行 |
| `DownloadManager.h/.cpp` | QProcess 封装：启动 yt-dlp、解析进度、完成信号 | ~60 行 |
| `VodHomeView.qml` | 新增「📥 B站下载」入口按钮 | ~10 行 |

### yt-dlp 命令参考

```
yt-dlp.exe --cookies cookies.txt -o "D:/downloads/%(title)s.%(ext)s" <bilibili_url>
```

标准输出中提取进度：`[download]  50.0% of ~200.00MiB at  5.00MiB/s`

### 依赖

- 已有：`yt-dlp.exe`、`cookies.txt`、FFmpeg（`C:\Users\25786\Desktop\BilibiliDownloader\`）
- 新增：无外部依赖，Qt 自带的 `QProcess` 即可

## v0.67 — 2026-06-07

### yt-dlp 视频下载器实现

**新增：** 内嵌 yt-dlp 视频下载面板，支持 B站/抖音/YouTube 等 1000+ 网站。输入链接 → 选择保存目录 → 实时进度 → 下载完成一键播放。

**技术要点：**
- `DownloadManager` C++ 类封装 `QProcess` 调 yt-dlp
- GBK 编码适配（`fromLocal8Bit`）支持中文文件名
- 解析 `[download] XX%` 进度 + `[Merger]` 合并路径
- `-f bv*+ba/b --merge-output-format mp4` 自动合并音视频
- cookies 文件可编辑/切换，默认定位 B站 cookies
- 下载浮窗每次打开自动清空上次状态

**修复：** `selectedFile.name` → `selectedFile.fileName`，消除 `undefined to QString` 警告

### 涉及文件

| 文件 | 变更 |
|------|------|
| `DownloadManager.h/.cpp` | 新增：yt-dlp QProcess 封装，进度解析，信号发射 |
| `DownloadPane.qml` | 新增：下载浮窗 UI，URL/目录/cookies 输入，进度条，播放按钮 |
| `VodHomeView.qml` | 改：新增「📥 下载」入口按钮；修复 `selectedFile.fileName` |
| `VodPlayerView.qml` | 改：控件自动隐藏动画 |
| `main.cpp` | 改：注册 `DownloadManager` 为 QML 上下文属性 |
| `CMakeLists.txt` | 改：添加 `DownloadManager` 和 `DownloadPane.qml` |

## v0.68 — 2026-06-07

### GPU shader YUV→RGB 渲染管线

**核心改动：** YUV→RGB 转换从 CPU `sws_scale` 迁移到 GPU OpenGL shader。渲染线程不再做 CPU 转换，YUV 三平面（Y/U/V）直传 `VideoRenderItem`，shader 内完成 TV range 偏移 + BT.709/BT.601 矩阵乘法 + HDR 亮度/对比度补偿。

**性能：** 4K 渲染线程 CPU 占用从 15-25ms/帧降至 ~0ms。省掉 RGB24 6MB/帧打包和上传带宽（YUV420P 仅 3MB/帧，3×GL_RED 纹理）。

**技术要点：**
- 色矩阵从 CPU 动态计算后通过 `glUniformMatrix3fv` 传入 shader，BT.709/BT.601 自动适配
- HDR 亮度补偿直接在 shader 中应用，无需 sws_scale 参数
- CUDA 硬解帧在解码线程预转为 YUV420P planar 格式，保证 shader 路径统一

### 涉及文件

| 文件 | 变更 |
|------|------|
| `VideoRenderItem.h` | 改：接口从 RGB24 单通道 → YUV 三平面直传；新增色矩阵/亮度设置方法 |
| `VideoRenderItem.cpp` | 改：3×GL_RED shader 替换 1×GL_RGB passthrough；YUV→RGB 矩阵 + 亮度补偿 |
| `VodController.cpp` | 改：渲染线程移除 sws_scale，YUV 直传；decode 线程保持 NV12→YUV420P |

---

## 附：渲染管线演进（学习参考）

### 旧方案：CPU sws_scale（v0.4 — v0.67）

```
解码线程                  渲染线程（CPU 瓶颈在这里）
┌─────────┐              ┌──────────────────────────────┐
│ 解码帧   │  ────队列──→ │ sws_scale YUV→RGB24 (15-25ms)│
│ (YUV)    │              │ ├ 色矩阵乘法 + range 扩展     │
└─────────┘              │ ├ 逐行打包拷贝 RGB buf         │
    ↓ CUDA               │ └ glTexImage2D(GL_RGB, buf)   │
┌─────────┐              └──────────────────────────────┘
│ NV12→   │                        ↓
│ YUV420P │                   shader: 纯透传
└─────────┘                gl_FragColor = texture2D(rgb)
```

**每帧 CPU 开销**（4K 2160p）：
- sws_scale 矩阵转换: ~12ms
- RGB 逐行打包: ~3ms
- glTexImage2D 上传: ~2ms（GL_RGB 6MB）
- **合计: ~17ms/帧**

### 新方案：GPU shader（v0.68+）

```
解码线程                  渲染线程（GPU 零开销）
┌─────────┐              ┌──────────────────────────────┐
│ 解码帧   │  ────队列──→ │ YUV 三平面直传 VideoRenderItem  │
│ (YUV)    │              │ Y plane → glTexImage2D(GL_RED) │
└─────────┘              │ U plane → glTexImage2D(GL_RED) │
    ↓ CUDA               │ V plane → glTexImage2D(GL_RED) │
┌─────────┐              └──────────────────────────────┘
│ NV12→   │                        ↓
│ YUV420P │               shader: YUV→RGB 矩阵
└─────────┘              ┌──────────────────────────────┐
                         │ yuv.r = tex(Y) - 0.0627      │
                         │ yuv.g = tex(U) - 0.5         │
                         │ yuv.b = tex(V) - 0.5         │
                         │ rgb = u_matrix * yuv          │
                         │ rgb += u_brightness           │
                         │ gl_FragColor = vec4(rgb,1.0) │
                         └──────────────────────────────┘
```

**每帧 CPU 开销**（4K 2160p）：
- YUV 直传 VideoRenderItem: ~0.1ms
- glTexImage2D ×3 上传: ~1ms（GL_RED 共 3MB）
- **合计: ~1ms/帧（17x 提速）**

### 关键差异

| | CPU sws_scale | GPU shader |
|------|------|------|
| YUV→RGB 在哪做 | CPU 单线程 | GPU 数千核心并行 |
| 每帧内存上传 | RGB24 6MB | YUV420P 3×1MB=3MB |
| 色矩阵切换 | sws_setColorspaceDetails | glUniformMatrix3fv |
| HDR 补偿 | sws_scale brightness 参数 | shader brightness uniform |
| 非 YUV420P 格式 | sws_getCachedContext 自适应 | decode 线程预转 YUV420P |
| 文件数 | 3 文件 | 2 文件（VideoRenderItem 加接口） |

## 附：音视频同步完整流程

### 数据流总览

```
解封装 (demux)         解码 (decode)            渲染 (render)
┌──────────┐         ┌──────────────┐        ┌──────────────────┐
│av_read_  │ packet  │avcodec_send  │ frame  │ 1. 取 PTS        │
│frame()   │ ──────→ │_packet()     │ ────→  │ 2. diff = vPTS   │
│          │         │avcodec_recv  │ 队列   │      - audioClock │
│          │         │_frame()      │        │ 3. diff>0 → Sleep│
└──────────┘         └──────────────┘        │ 4. diff<-0.1→丢帧│
                    ↓ CUDA 路径额外步骤       │ 5. YUV→GPU shader│
              ┌─────────────────────┐        └──────────────────┘
              │ 1. av_hwframe_     │                  ↓
              │    transfer_data() │          ┌──────────────┐
              │ 2. 保存 PTS → 回写 │          │ VideoRender  │
              │ 3. NV12→YUV420P    │          │ Item::update │
              └─────────────────────┘          │ VideoFrame() │
                                              └──────────────┘
```

### 1. PTS 来源（解封装 → 解码）

- `av_read_frame()` 从容器（MP4/MKV）读取 packet，携带 `packet->pts`/`packet->dts`
- demux 线程按流索引分派 packet 到 `m_videoPacketQueue` / `m_audioPacketQueue`
- 解码线程 `avcodec_send_packet()` → `avcodec_receive_frame()` 产出 `AVFrame`
- 解码器自动从 packet PTS 计算 `frame->best_effort_timestamp`（最可靠的时间戳）
- **关键字段：** `frame->best_effort_timestamp` — 失效时 fallback 到 `frame->pts`

### 2. 时间基准（time_base）

- `m_videoTimeBase = av_q2d(m_formatCtx->streams[i]->time_base)` — 在 `finishStartPlayVod` 初始化
- PTS 是整数刻度，乘以 time_base 得到秒数：`videoTime = vPts × m_videoTimeBase`

### 3. CUDA 硬解 PTS 保护（v0.65 修复）

CUDA 解码帧存在 GPU 显存中（`AV_PIX_FMT_CUDA`），`av_hwframe_transfer_data()` 只传像素不传元数据。**PTS 必须在传输前保存、传输后手动写回：**

```cpp
if (frame->format == AV_PIX_FMT_CUDA) {
    int64_t pts = frame->pts, dts = frame->pkt_dts, dur = frame->duration;
    int64_t bestPts = frame->best_effort_timestamp;
    av_hwframe_transfer_data(sw, frame, 0);  // GPU→CPU 像素拷贝
    av_frame_unref(frame);                     // 释放 GPU 帧
    av_frame_move_ref(frame, sw);              // 替换为 CPU 帧
    frame->pts = pts;                          // ← 手动恢复 PTS
    frame->pkt_dts = dts;
    frame->duration = dur;
    frame->best_effort_timestamp = bestPts;
}
```

**不这么做的后果：** `vPts == AV_NOPTS_VALUE` → diff = `-5.76e14` → 永不 Sleep → 视频疯跑、音画彻底分离。

### 4. 音频时钟（参考时钟源，v0.79 更新：字节计数）

- 音频是主时钟（audio master），视频跟随音频
- `m_audioDevice->getCurrentAudioTime()` 返回声卡当前播放到第几秒
- v0.79 起时钟改为**字节计数推进**：每次 memcpy 后 `m_currentAudioTime += (bytes/4/44100) × m_speed`
- 替代原来的 `frame->pts × m_timeBase`，消除 pts 在 SoundTouch 压缩后与实际播出时长不匹配的问题
- 倍速时 `m_speed` 由 `setSpeed()` 同步写入

### 5. 同步决策（渲染线程每帧执行，v0.79 更新）

```cpp
int64_t vPts = videoFrame->best_effort_timestamp;
if (vPts == AV_NOPTS_VALUE) vPts = videoFrame->pts;
if (vPts == AV_NOPTS_VALUE) vPts = videoFrame->pkt_dts;  // 三级 fallback

double audioClock = m_audioDevice ? m_audioDevice->getCurrentAudioTime() : 0.0;
double diff = (vPts * m_videoTimeBase) - audioClock;  // 正=超前，负=落后

if (diff > 0.005) {
    // 视频超前音频 → Sleep 等音频追上来
    Sleep(min(diff * 1000, 100));   // 最多等 100ms
} else if (diff < -0.1 && m_videoFrameQueue.size() > 0) {
    // 视频落后 >100ms 且有后备帧 → 丢当前帧追赶
    av_frame_free(&videoFrame);
    continue;
}
// 正常：diff 在 [-100ms, +5ms] 区间 → 直接渲染
```

### 6. NV12/P010→YUV420P 转换（v0.80 更新：CPU 轻量拆 UV）

CUDA 回传后帧格式为 P010(158) 或 NV12(23)，GPU shader 需要 YUV420P 三平面格式。
v0.80 起不再用 sws_scale 做矩阵转换，改为 CPU 纯 memcpy 级拆交错 UV：

```cpp
// 8-bit NV12: UV 交错 2 字节一对 → 拆为独立 U/V 平面
// 10-bit P010: UV 交错 4 字节一对 → 拆为独立 U/V 平面（每个像素 2 字节）
for (int row = 0; row < h/2; row++) {
    for (int col = 0; col < w/2; col++) {
        dstU[col] = src[col * uvPairBytes];           // U from even bytes
        dstV[col] = src[col * uvPairBytes + pixelBytes]; // V from odd bytes
    }
}
```

10-bit 自动检测：`yStride >= w * 2` → `is10bit=true`，Y/U/V 均按 16-bit 处理，
纹理自动选择 `R16_UNORM`。CPU 开销从 ms 级降到 μs 级。

### 7. 丢帧策略设计（v0.79 更新：动态阈值）

| 条件 | 动作 | 原因 |
|------|------|------|
| `diff > 5ms` | Sleep(min(diff*1000, 80)) | 视频太快，等音频（上限 80ms） |
| `diff < -(0.1×spd)` | 丢帧 + continue | 视频太慢，牺牲一帧追音频；阈值随倍速缩放 |
| `-(0.1×spd) ≤ diff ≤ 5ms` | 正常渲染 | 在容忍范围内 |
| `m_videoFrameQueue.size() == 0` | 即使落后也不丢 | 没有后备帧，丢帧会黑屏 |

2x 倍速时阈值放大到 -200ms，避免过度丢帧。

### 8. 解码器选择（v0.65 硬解 + v0.78 AV1 软解）

**为什么需要：** RTX 3060 同时支持 CUDA 硬解和 CPU 软解。硬解 4K 解码 3-4x 提速，
但不是所有 codec 都支持——AV1 硬解需要 Ada Lovelace (RTX 40xx)，Ampere 不支持。
另外 `avcodec_find_decoder(AV1)` 在部分 FFmpeg 构建下默认返回 `av1_cuvid`
而非 `libdav1d`，强制上硬解会报 `Invalid pkt_timebase`，导致 OBU 解析错误。

**实现：** `finishStartPlayVod` 中先检测 `codec_id == AV_CODEC_ID_AV1`，
AV1 单独分支：`avcodec_find_decoder_by_name("libdav1d")` + `thread_count=0`
（dav1d 自管线程池），跳过整个 `av_hwdevice_ctx_create(CUDA)`。其余 HEVC/H.264/VP9
走 CUVID 硬解路径，失败自动降级软解。

### 9. Seek 机制 + AV1 关键帧扫描（v0.78）

**为什么需要：** 原 seek 流程 `avformat_seek_file` 先于 `avcodec_flush_buffers`，
解码器内部残留旧帧和队列数据在 seek 后才被刷新，stale 帧时间戳污染新位置。
`avcodec_flush_buffers` 只在 demux 线程拿锁执行，解码线程在锁外无锁 pop 队列，
刚 flush 完下一秒旧包可能已被 pop → 竞态窗口。AV1 无关键帧信息时 demux 喂给
dav1d 的第一包不是 keyframe → `Error parsing OBU data` 连续 46 条。

**实现：** `m_seekFlushing` 原子栅栏阻断解码线程消费（seek 前置位 + Sleep(30ms)
等解码线程进入休眠循环，完成后释放）；flush 先于 seek 的正确顺序；AV1 冷启动
和 seek 后均扫描到第一个 `AV_PKT_FLAG_KEY` 才开始入队（上限 300 包）。

### 10. EOF 冲水管线（v0.75）

**为什么需要：** 播放到结尾时 demux 遇 EOF 无退出机制 → 空转；seek 后
`queue.clear()` 不唤醒条件变量 → 等待线程阻塞；重启播放时队列 abort 标志
未重置 → 新线程 pop 立即返回 null 退出；音频解码线程收到哨兵包(0x1)直接
传给 `avcodec_send_packet` 崩溃。

**实现：** 4 线程 FSM 冲水包排水管线：
```
Demux EOF → push 冲水包(s_flushPktMarker) → 休眠等待 Seek/Stop
Decode   → 收到冲水包 → drain 解码器 → push 冲水帧(s_flushFrMarker)
Render   → 收到冲水帧 → onPlaybackEOF → 暂停态 + 画面定格
```
队列 `clear()` 加 `m_cond.notify_all()`；哨兵标记跳过 `av_packet_free`；
`startPlayVod` 中 `queue.reset()` 清除上次 abort。

### 11. 队列背压（v0.78）

**为什么需要：** `runDemux` 和 `runVideoDecode` 在队列满时用 `Sleep(10)` 轮询，
低功耗设备上每 10ms 唤醒一次但不做任何工作，持续占用 CPU。

**实现：** AVPacketQueue / AVFrameQueue 新增 `m_condNotFull` + `waitUntilBelow()`：
消费者 `pop()` 取出数据后 `notify_one` 唤醒生产者；`abort()`/`clear()` 对两个 CV
都 `notify_all`。背压改为阻塞等待，暂停/flush 状态保留短 Sleep（无对应 CV）。

### 12. 倍速架构（v0.79）

**为什么需要：** 用户需 0.5x-2x 无级变速，保持音调不变。原播放器无此功能。

**音频线（SoundTouch WSOLA）：** `swr_convert` 输出 int16_t PCM → `SoundTouch.putSamples()`
→ `receiveSamples()` → PCMFrame 入队。1x 时不走 SoundTouch（直通原路径），
非 1x 时走 WSOLA 管线。`setSpeed` 只改 `m_speedPercent`(atomic) + ST `clear+setTempo`
+ 预喂 4096 帧静音消除冷启动 + `m_audioDevice->setSpeed()`。

**时钟（字节计数）：** `AudioPlayDevice::readData` 每次 memcpy 后
`m_currentAudioTime += (bytes/4/44100) × m_speed`，替代 `pts × timeBase`。

**队列水位控制：** `runAudioDecode` 循环末尾检查 `m_audioQueue.getByteSize()`，
超过 200ms 数据时 `Sleep(5)` 节流，保证切速后最多 200ms 旧速惯性。

**视频线：** AV 同步 `diff = vPts × timeBase − audioClock`（不除 spd，时钟已自然加速）。
丢帧阈值 `-(0.1 × spd)` 动态缩放。

**涉及文件：** `VodController.h/cpp`、`AudioPlayDevice.h/cpp`、`AudioFrameQueue.h`、
`VodPlayerView.qml`、`CMakeLists.txt`、`3rdparty/soundtouch/`。

### 13. 资源清理（v0.78）

**为什么需要：** `stopPlayVod` 原用 `Sleep(200)` 等待工作线程退出——网络流慢时
demux 卡在 `av_read_frame` 超过 200ms，fmtCtx 已被 zombie 释放 → use-after-free。

**实现：** `shared_ptr<atomic<bool>>` 存活标志：`finishStartPlayVod` 创建 flag，
4 个工作线程 lambda 各持一份引用（init-capture）。`stopPlayVod` 置 flag=false
+ abort 队列唤醒所有线程。zombie 持有最后一份引用，
`while (use_count() > 1) Sleep(10)` 等待所有工作线程 lambda 析构完毕，
再安全释放 FFmpeg 资源。

### 14. HDR 渲染管线（v0.76）

**为什么需要：** HLSL PS 早期只有 `pq2lin()` 一条路径，SDR 视频也走 PQ EOTF →
色彩暗沉。HDR `exposure = 25.0` 硬编码，不同视频 MaxCLL 差异巨大（400-4000 nit），
固定曝光导致高亮度过曝、低亮度偏暗。HDR 高光区经 PQ EOTF × 曝光后线性值
可达 10+ scRGB，直接上屏过曝发白。

**实现：** PS 中 `gamma` 字段区分 SDR/HDR 路径（`gamma=0`→PQ EOTF，`gamma=2.4`→pow(rgb,2.4)）。
MaxCLL 自适应曝光：`exposure = 80/sqrt(MaxCLL/100)`，MaxCLL 从 `AV_PKT_DATA_CONTENT_LIGHT_LEVEL`
side data 读取。Reinhard 色调映射：PS 最后 `lin = lin/(lin+1)` 压制极端高光。

### 15. 多音轨 + R128 归一化（v0.77）

**为什么需要：** 部分视频容器内有多个音频流（多语言/多声道），原播放器只能播放默认流。
不同视频音量差异大，切视频需要手动调音量。

**实现：** `AudioManager` 扫描容器所有音频流 → QML ComboBox 显示语言-编解码 →
`switchAudioTrack()` 干净切换（后台线程重建 codec，主线程微秒级返回）。
EBU R128 帧级 RMS 平滑增益 → 目标 -20dBFS，`applyGain()` 在音频入队前处理。

---

## 优化方案与功能路线图

> 已完成项用 ✅ 标记，不适用项已删除

### 已完成

| 项目 | 版本 | 说明 |
|------|------|------|
| ✅ GPU shader YUV→RGB | v0.68 | 渲染线程 CPU 降至 ~0ms |
| ✅ CUDA GPU 硬解 | v0.65 | RTX 3060 4K 解码 3-4x 提速 |
| ✅ 多编码支持 | v0.3 | H.265/VP9/AV1 全部可用 |
| ✅ 音视频同步 + 丢帧 | v0.68 | 超前 sleep，落后 >100ms 跳帧 |
| ✅ 本地文件打开 | v0.66 | FileDialog 选本地视频 |
| ✅ yt-dlp 下载器 | v0.67 | 支持 1000+ 网站，进度+播放 |
| ✅ 控件自动隐藏 | v0.65 | 3 秒无操作淡出 |
| ✅ seek 后 HDR 发灰 | v0.6 | 回退无 filter，shader 持续生效 |

### 待实现

| 优先级 | 功能 | 说明 | 投入 |
|------|------|------|------|
| 高 | HDR 亮度滑块 | 当前写死 +0.1，不同 HDR 片源差异大，用户自己调 | 小 |
| 高 | 快捷键完善 | 全屏(F)、静音(M)、音量上下、下一集(N) | 小 |
| 高 | 字幕支持 | FFmpeg 提取内嵌字幕 → QML Text 渲染 | 中 |
| 中 | 播放列表 | 右侧可折叠列表，本地文件夹/下载历史自动组列表 | 中 |
| 中 | 播放历史 | SQLite 存记录，主页「继续观看」 | 中 |
| 中 | 下载队列 + 断点续下 | 多任务排队 + `--continue` | 中 |
| 低 | 弹幕引擎 | B站弹幕 XML → QML Canvas | 中 |
| 低 | 直播流接入 | 现有 livecontroller + RTMP/HLS | 中 |
| 低 | 在线字幕搜索 | opensubtitles API | 小 |
| 远期 | 插件系统 | Lua/Python 脚本扩展 | 大 |
| 远期 | 媒体库 | 海报墙、刮削 | 大 |
| 远期 | 10-bit 全链路 | YUV→RGB16 + HDR 直通 | 大 |

---

## 架构设计：D3D11 渲染后端（策略模式）

### 类图

```
        ┌─────────────────────┐
        │   IVideoRenderer    │  ← 抽象接口（纯虚类）
        │  updateFrame()      │
        │  setColorMatrix()   │
        │  setBrightness()    │
        └──────┬──────┬───────┘
               │      │
      ┌────────┘      └────────┐
      ↓                        ↓
┌─────────────────┐  ┌─────────────────────┐
│OpenGLRenderer   │  │D3D11Renderer        │
│(QQuickFBO)      │  │(QSGRenderNode +     │
│                 │  │ ID3D11Device)       │
│Linux/macOS 保底 │  │Windows 专享         │
└─────────────────┘  └─────────────────────┘
```

### 接口定义

```cpp
class IVideoRenderer {
public:
    virtual ~IVideoRenderer() = default;
    virtual QQuickItem* item() = 0;  // 返回可挂到 QML 的 Item
    virtual void updateFrame(int w, int h, const uint8_t* y, const uint8_t* u, const uint8_t* v,
                             int yStride, int uvStride) = 0;
    virtual void setColorMatrix(const float mat[9]) = 0;
    virtual void setBrightness(float brightness, float contrast) = 0;
};
```

### 编译期选择

```cpp
// main.cpp
#ifdef _WIN32
#include "D3D11Renderer.h"
#else
#include "OpenGLRenderer.h"
#endif
```

### 改动范围

| 层 | 文件 | 改动 |
|------|------|------|
| 接口 | `IVideoRenderer.h` | 新增 ~20 行 |
| OpenGL | `VideoRenderItem.h/.cpp` | 实现接口，改类名 |
| D3D11 | `D3D11Renderer.h/.cpp` | 新增 ~400 行 |
| 入口 | `main.cpp` | `#ifdef` 选后端 |
| QML | `VodPlayerView.qml` | 类型名改 `renderer.item()` |
| 链接 | `CMakeLists.txt` | Windows 链 `d3d11.lib` |

## v0.70 — 2026-06-07

### 策略模式渲染架构 + D3D11 后端

**架构设计：**

```
IVideoRenderer (抽象接口)
├── VideoRenderItem (OpenGL) ← 当前主力，Linux/macOS 保底
└── D3D11Renderer (D3D11)   ← 待集成验证，Windows 专享
```

编译期 `#ifdef _WIN32` 选后端，QML 统一类型名 `VideoRenderer`，VodController 通过 `IVideoRenderer*` 调用。

**D3D11 后端能力：**
- HLSL 像素着色器 YUV→RGB 矩阵转换
- 3×R8_UNORM 纹理 + constant buffer 传矩阵/亮度
- `IDXGISwapChain1` 直出，支持原生 HDR 元数据扩展
- 同接口 `updateFrame` / `setColorMatrix` / `setBrightness`

**D3D11 独立测试验证（2026-06-07）：**

```
D3D11Test 逐层剥离测试：
  红色清屏 → ✓ Device/Swapchain/Present 管线通
  纯绿shader → ✓ VS/PS/InputLayout 管线通
  纹理采样   → ✗ 黑屏 → 定位到 Culling → ✓ 修复
```

| 问题 | 根因 | 修复 |
|------|------|------|
| RTV 泄漏 | 每帧 `CreateRenderTargetView` 不释放 | `ReleaseAndGetAddressOf()` 复用 |
| 背面剔除 | 默认 `D3D11_CULL_BACK`，TriangleStrip 第二个三角形顶点绕序在 NDC 空间为顺时针被剔除 | 添加 `D3D11_CULL_NONE` 光栅化状态 |
| PS 编译失败 | MSVC 对 `R"(...)"` 原始字符串中的 `)` 误解析为结束符 | 换用 `"...\n"` 字符串拼接 |

**MSVC 编译适配：**
- `winsock2.h` 优先包含（`/FIwinsock2.h`），解决 FFmpeg winsock 冲突
- `WIN32_LEAN_AND_MEAN` + `_WINSOCKAPI_` 全局定义
- Qt 6.10.3 MSVC 2022 64-bit 工具链
- FFmpeg BtbN Windows 共享版 (.lib + .dll)
- SDL2 MSVC 版替换 MinGW 版

**当前状态：** OpenGL 主力可用，D3D11 后端代码完成待集成验证

### 涉及文件

| 文件 | 变更 |
|------|------|
| `IVideoRenderer.h` | 新增：抽象接口 ~20 行 |
| `D3D11Renderer.h/.cpp` | 新增：D3D11 渲染后端 ~300 行 |
| `D3D11Test.cpp` | 新增：D3D11 独立测试程序 |
| `VodController.h/.cpp` | 改：`VideoRenderItem*` → `IVideoRenderer*` 接口调用 |
| `VodPlayerView.qml` | 改：通用类型名 `VideoRenderer` |
| `main.cpp` | 改：`qmlRegisterType<VideoRenderItem>("VideoRenderer")` |
| `CMakeLists.txt` | 改：MSVC 编译支持 + D3D11 链接 + `/FIwinsock2.h` |
