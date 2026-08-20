# haha_player — 面试项目总结

---

## 一句话

基于 **C++17 / Qt 6 / FFmpeg** 实现的**点播播放 + 局域网直播一体化项目**，包含多线程点播播放器、桌面+摄像头 PIP RTMP 推流、RTMP 拉流观看、实时弹幕通信和 13 分类日志可观测系统。

---

## 项目背景

- 个人技术实践项目，覆盖点播播放 → 视频采集 → 编码 → 推流 → 拉流 → 渲染 → 弹幕全链路
- 场景：本地/网络点播播放；局域网主播推流，其他客户端拉流观看
- 技术栈：C++17、Qt 6.10、FFmpeg 7.x、DXGI Desktop Duplication、WASAPI、NVENC、DirectComposition、RTMP、TCP、SoundTouch
- 构建：CMake + MSVC 2022，Windows 11

---

## 整体架构

```
┌────────────────────────────────────────────────────┐
│                  QML UI 层                          │
│  MainRoomView │ LiveWatchRoomView │ VodHomeView    │
│  VodPlayerView │ LogWindow (独立 Window)            │
├────────────────────────────────────────────────────┤
│          C++ Controller 层 (QObject)                │
│  LiveController │ VodController │ LogController    │
├────────────────────────────────────────────────────┤
│               业务逻辑层（纯 C++）                   │
│  LiveApp → LiveSession → Capture + Encode + Push   │
│  VodController → Open → Demux → Decode → Render    │
│  DanmakuServer / DanmakuClient (TCP)               │
├────────────────────────────────────────────────────┤
│           Logger（13 分类 + ring buffer）           │
└────────────────────────────────────────────────────┘
```

---

## 主播端推流链路

```
DesktopCaptureDXGI (DXGI Desktop Duplication)
    │  BGRA, ~60fps
    ▼
┌──────────────────────┐
│   PIP 合成 (swscale)  │  ← CameraCapture (Media Foundation)
│  BGRA → NV12         │     NV12, 30fps
└──────┬───────────────┘
       │ NV12
       ├──────────────────────────┐
       ▼                          ▼
VideoEncoderH264 (NVENC)     D3D11Renderer / DComp
    │ H.264                       (本地预览，旁路)
    ▼
    │                    AudioCaptureWASAPI (float PCM, 48000Hz 2ch)
    │                         │
    │                         ▼
    │                    AudioEncoderAAC (FFmpeg AAC encoder)
    │                         │ AAC ADTS
    ▼                         ▼
    └──────────┬──────────────┘
               ▼
         LivePusher (FLV mux → RTMP push)
               │
               ▼
         SRS / nginx-rtmp (rtmp://localhost/live/test)
```

### 线程模型（主播端）

| 线程 | 职责 |
|------|------|
| mainLoop | 桌面采集 → PIP 合成 → 视频编码 → 推流，按帧率节拍 |
| cameraLoop | 摄像头采集 → NV12 缓存，独立于主帧率 |
| audioLoop | 麦克风读取 → RMS/peak → noise gate → gain → limiter → AAC 编码 |
| QT main thread | QML UI 事件循环 |

---

## 点播播放器链路

```
本地文件 / HTTP 网络 URL / RTMP URL
    │
    ▼
VodController::startPlayVod(url)
    │
    ├─ avformat_open_input()
    ├─ avformat_find_stream_info()
    ├─ 查找 video/audio stream
    ├─ 初始化视频解码器（D3D11VA 优先，预留 NVIDIA CUVID fallback，失败回退软解）
    ├─ 初始化音频解码器 + swr_convert 重采样
    └─ 创建 QAudioSink + AudioPlayDevice

┌──────────────────────────────────────────────┐
│                 runDemux                     │
│         av_read_frame → AVPacket             │
│       ┌──────────────┴──────────────┐        │
│       ▼                             ▼        │
│  Video Packet Queue          Audio Packet Queue
│       │                             │        │
│       ▼                             ▼        │
│  runVideoDecode              runAudioDecode  │
│  avcodec_send_packet         avcodec_send    │
│  avcodec_receive_frame       _packet/receive │
│       │                      swr_convert     │
│       ▼                             ▼        │
│  Video Frame Queue        Audio Frame Queue  │
│       │                             │        │
│       ▼                             ▼        │
│  runVideoRender            AudioPlayDevice   │
│  D3D11/DComp 或 OpenGL     QAudioSink        │
│                             驱动音频时钟      │
└──────────────────────────────────────────────┘
```

### 核心能力

| 能力 | 实现 |
|------|------|
| 本地文件播放 | `avformat_open_input` |
| 网络 URL | HTTP URL → FFmpeg 网络协议 |
| RTMP 拉流观看 | `rtmp://host/live/stream`，复用点播全部链路 |
| Pause / Resume | 暂停音频输出 + 渲染推进 |
| Seek | 清空队列 → `avformat_seek_file` → flush codec → 重建同步 |
| Stop / EOF | ZombieResources 清理 + `onPlaybackEOF` |
| 倍速播放 | SoundTouch tempo 处理音频，视频跟随音频时钟 |
| 音量控制 | `QAudioSink::setVolume(0.0~1.0)` |
| 多音轨切换 | AudioManager 扫描 → 切换时重建解码器 + swr，视频不中断 |
| 硬解 | D3D11VA 优先，预留 NVIDIA CUVID fallback，失败回退软解 |
| 渲染 | D3D11 + DirectComposition（MSVC），OpenGL（跨平台 fallback） |
| 生命周期 | clearVideoRenderer → releaseDComp → stop → pop |

### 线程模型（播放器）

| 线程 | 职责 |
|------|------|
| runDemux | `av_read_frame()` → 分离音视频 AVPacket → push 队列 |
| runVideoDecode | AVPacket → AVFrame，`avcodec_send_packet / avcodec_receive_frame` |
| runAudioDecode | AVPacket → AVFrame → `swr_convert` → PCM |
| runVideoRender | AVFrame → 渲染，等待音频时钟 |
| AudioPlayDevice | QAudioSink 回调 → 从 FrameQueue 取 PCM → 输出 |
| QT main thread | QML UI，控制播放状态 |

**队列解耦：**

| 队列 | 生产者 | 消费者 | 同步 |
|------|--------|--------|------|
| Video Packet Queue | runDemux | runVideoDecode | `abort()` / `waitUntilBelow()` |
| Audio Packet Queue | runDemux | runAudioDecode | 同上 |
| Video Frame Queue | runVideoDecode | runVideoRender | `abort()` |
| Audio Frame Queue | runAudioDecode | AudioPlayDevice | `abort()` |

---

## 音视频同步（点播）

**主时钟：音频时钟。**

1. AudioPlayDevice 根据已消费 / 已写入播放设备的 PCM 字节数，结合采样率**估算**当前音频时间（秒），减去设备缓冲延迟补偿
2. 视频帧 PTS → `time_base` 转换为秒
3. 帧时间早于音频时钟 → 等待（Sleep/yield）
4. 帧时间落后过多 → 丢帧追赶
5. Seek 后清空全部队列 + `avcodec_flush_buffers` → 重建同步基准
6. Pause 时暂停音频输出和渲染推进
7. 倍速时 SoundTouch 改变音频消费品速度，视频跟随新音频时钟

---

## Seek 流程

```
1. UI → seekRelative(seconds)
2. m_isSeeking = true（阻止线程消费旧数据）
3. 清空 video/audio packet queue + frame queue
4. avformat_seek_file(m_formatCtx, ...)
5. avcodec_flush_buffers(videoCtx + audioCtx)
6. 重置 AudioPlayDevice 音频时间
7. m_isSeeking = false → 恢复 demux/decode/render
8. 重新以音频时钟建立 A-V 同步
```

---

## 倍速播放

- `m_speedPercent`：100 = 1.0x, 200 = 2.0x
- SoundTouch `setTempo(speed)` 改变音频播放速度，尽量保持音调
- 视频不单独变速，跟随音频时钟（消费快 → 时钟推进快 → 视频判定等待更短/丢帧）
- 切速时清空 SoundTouch 缓冲 + 预喂静音帧避免冷启动卡顿
- 音频队列高水位时暂停 demux 等待消费

---

## 多音轨切换

```
1. AudioManager::scanTracks(m_formatCtx) → 扫描所有音频流
2. UI 展示音轨列表
3. 用户选择 index
4. 清空旧音频 packet queue（abort + reset）
5. 释放旧解码器（avcodec_free_context）+ 旧 swr（swr_free）
6. 从新音轨 codecpar 重建解码器 + swr
7. 重置 AudioPlayDevice 音频时钟（当前播放位置继续）
8. 重启 runAudioDecode
9. 视频链路不中断
```

---

## 点播与直播观看复用关系

```
VodController
    │
    ├─ 点播路径：本地文件 / HTTP URL
    │   ├─ open → demux → decode → render
    │   ├─ UI: VodPlayerView（seek / progress / speed / volume / audio track）
    │   └─ 退出: clearVideoRenderer + releaseDComp → suspendPlay → pop
    │
    └─ 直播观看路径：RTMP URL
        ├─ 同一套 open → demux → decode → render
        ├─ UI: LiveWatchRoomView（Play / Stop / Back + 弹幕）
        ├─ 退出: clearVideoRenderer + releaseDComp → stopPlayVod → pop
        └─ WatchCrash 修复同时惠及点播网络 URL
```

---

## 弹幕通信

```
主播端: DanmakuServer (QTcpServer, port 8081)
            │ TCP, JSON
            ▼
观众端: DanmakuClient (QTcpSocket)
            │
            ▼
    QML ListView（右侧弹幕列表）+ 漂浮动画（NumberAnimation）
```

---

## 日志系统

```
各模块 → Logger::info/warn/error/debug(category, fmt, ...)
            │
            ▼
    Logger ring buffer (std::deque<LogItem>, max 500, mutex 保护)
            │ copyRecentLogs()
            ▼
    LogController (QObject, QTimer 500ms 轮询)
            │ level/category 过滤 → QVariantList
            ▼
    LogWindow.qml (独立 Window, Qt.Tool, 不被 DComp 覆盖)
            │ ListView: time | DBG/INF/WRN/ERR | category | message
            ▼
    用户可见（Pause / Clear / Level / Category 过滤, --quiet / --no-stats CLI）
```

### 分类体系

| 分类 | 覆盖模块 |
|------|---------|
| Live | LiveController, LiveApp |
| LiveSession | LiveSession 生命周期 |
| Video | DesktopCapture, Camera, Encoder, D3D11 |
| Audio | AudioCapture, AudioEncoder, AudioPlayer |
| Pusher | LivePusher |
| Vod | VodController |
| Danmaku | 弹幕 |
| Network | 网络连接 |
| UI | QML / Qt 消息 |
| FFmpeg | FFmpeg 内部 |
| Stats | [PIPAV] 统计（默认隐藏） |

### CLI 控制

```
--quiet     → setLevel(Error) + setStatsEnabled(false) + av_log(AV_LOG_ERROR)
--no-stats  → setStatsEnabled(false)
--log-level warn/error/debug → 独立等级
```

---

## 音频处理

```
WASAPI 采集 (float PCM, 48000Hz, 2ch)
    │
    ▼
计算 peak / rms
    │
    ▼
Noise Gate (soft knee)
    │  rms < gate×0.5 → 静音
    │  gate×0.5 ~ gate → 平滑过渡
    │  rms ≥ gate → 全通过
    ▼
Mic Gain (默认 1.0x，可调)
    │
    ▼
Limiter / Clamp [-1.0, 1.0]
    │
    ▼
AAC Encoder (float → FLTP → AAC ADTS)
    │
    ▼
静音时写零 PCM 保持 PTS 连续
```

---

## 核心技术难点

### 1. 无推流时 Play 再返回崩溃（WatchCrash）

**根因**：`avformat_open_input(&m_formatCtx, ...)` 阻塞期直接操作成员指针。返回时 `stopPlayVod()` 将其放入 ZombieResources 异步释放 → use-after-free。

**解决**：
- open 线程使用局部 `AVFormatContext* openCtx`，成功后 invokeMethod lambda 交还
- stop 在 opening 阶段只设 `m_isAbortRequest = true`，不释放任何资源
- `m_sessionId` / `m_openGeneration` 过滤过期回调
- `interrupt_callback`：`m_isAbortRequest` + 5s 超时

### 2. DComp 原生层覆盖 QML UI

**根因**：DirectComposition 是独立于 Qt Quick 的 DWM 合成层，QML z-order 无法覆盖。

**解决**：
- 日志窗口从 `Popup` → 独立 `Window`（`Qt.Tool`）
- 退出前：`clearRenderer → releaseDComp → stop → pop`，析构函数兜底

### 3. Mic 静音导致 AAC 断流

**根因**：直接丢弃音频包，AAC 内部状态不连续，PTS 跳跃。

**解决**：静音时 PCM buffer 写 0，继续编码，PTS 连续。

### 4. Start / Stop 防重入

**解决**：`m_isOpening` / `m_isStopping` / `m_isStarting` 状态守卫，idempotent guard。

### 5. 高频日志刷屏

**解决**：pkt# / KEYFRAME / srcTex → Debug；[PIPAV] → Stats 分类默认隐藏。

### 6. Seek 后音画不同步

**根因**：旧 packet / frame 残留在队列，解码器缓存旧帧。

**解决**：清空队列 + `avcodec_flush_buffers` + 重置音频时钟 → 重建同步。

### 7. 倍速同步

**根因**：音频消费速度改变 → 视频必须跟随。

**解决**：SoundTouch tempo → 音频时钟驱动视频判定。

---

## 性能指标

| 指标 | 数值 | 说明 |
|------|------|------|
| encFps | 30~31 | 编码帧率稳定 |
| camFps | 29~31 | 摄像头采集帧率 |
| audioWr | 47~49/s | AAC 包写入速率 |
| audSamps | ~48000 | 音频采样率 |
| queue | ≈0 | 无积压 |
| A-V | 稳定 | 不持续扩大，通常几十毫秒内 |
| 推流延迟 | ~2s | 局域网 RTMP |

---

## 简历描述

### 简洁版

> 独立完成基于 C++/Qt/FFmpeg 的点播播放与局域网直播一体化项目。实现多线程点播播放器（demux/decode/render、A-V 同步、seek、倍速、多音轨）、桌面+摄像头 PIP RTMP 推流、RTMP 拉流观看、弹幕通信和 13 分类日志系统。解决 avformat_open_input 阻塞期 stop 崩溃、DComp 覆盖 QML、Mic 静音 AAC 断流等稳定性问题。

### 技术细节版

> **haha_player** — C++17 / Qt 6 / FFmpeg 音视频播放与直播项目
>
> - **点播播放器**：FFmpeg demux/decode/render 多线程，AVPacket/AVFrame 队列解耦；音频时钟为主 A-V 同步；支持 seek、pause/resume、SoundTouch 倍速、音量控制、多音轨切换；D3D11VA 硬解优先
> - **推流采集**：DXGI Desktop Duplication + Media Foundation 摄像头 + WASAPI 麦克风；NVENC H.264 + FFmpeg AAC 编码；swscale PIP 合成；D3D11/DComp 本地预览
> - **RTMP 拉流**：复用点播 VodController 链路；解决 opening 阶段 stop 崩溃（局部 AVFormatContext + sessionId 过滤 + interrupt 5s timeout）
> - **渲染**：D3D11 + DirectComposition；解决 DComp 原生层覆盖 QML 问题（独立 Window + 退出前 detach 生命周期）
> - **日志**：13 分类 Logger + ring buffer + QML 日志面板（分类/等级过滤、暂停、清空），`--quiet` CLI
> - **音频**：float PCM → RMS/peak → soft-knee noise gate → gain → limiter → AAC；静音写零 PCM 保流
> - **弹幕**：QTcpServer/QTcpSocket TCP + QML 列表和漂浮动画

### C++ 音视频版（5-6 条）

> **haha_player — C++ 音视频播放与直播系统**
>
> - 基于 FFmpeg 实现 demux / decode / render 多线程播放器，AVPacket/AVFrame 队列解耦，音频时钟为主实现 A-V 同步，支持 seek、倍速（SoundTouch tempo）、多音轨切换
> - 实现 DXGI Desktop Duplication 桌面采集 + Media Foundation 摄像头 PIP + WASAPI 麦克风采集，NVENC H.264 硬编码 + FFmpeg AAC 编码，FLV 封装 RTMP 推送
> - 解决 `avformat_open_input` 阻塞期 stop 导致的 use-after-free 崩溃：改为局部 AVFormatContext、sessionId 回调过滤、interrupt_callback 5s 超时
> - 解决 Mic 静音直接丢包导致 AAC 断流：改为写零 PCM 保持 PTS 连续，audioWr 稳定不中断
> - 实现 float PCM 音频处理链：RMS/peak 计算 → soft-knee noise gate → gain → limiter/clamp
> - RTMP 拉流观看复用点播 VodController 全部链路；解决 DComp 原生合成层覆盖 QML 问题（独立 Window + 退出前 detach 生命周期）

### Qt 客户端版（5-6 条）

> **haha_player — Qt/QML 音视频客户端**
>
> - 基于 Qt 6 / QML 实现多页面架构：点播首页（VodHomeView）、播放页（VodPlayerView）、直播推流控制台（MainRoomView）、直播观看页（LiveWatchRoomView），StackView 路由
> - C++ QObject Controller 层（LiveController / VodController / LogController）通过 Q_INVOKABLE + Q_PROPERTY + setContextProperty 与 QML 交互，线程安全回调 invokeMethod
> - 点播播放器 UI：进度条、seek、pause/resume、倍速选择、音量、多音轨切换菜单，全部由 VodController 驱动
> - 解决 DirectComposition 原生层覆盖 QML Popup 问题：日志面板改为独立 Window（Qt.Tool），页面退出前显式 releaseDComp 释放原生资源
> - 自研日志系统：LogController QTimer 500ms 轮询 Logger ring buffer，LogWindow 独立窗口支持 Pause/Clear/Level/Category 过滤，`--quiet` CLI 控制
> - 弹幕系统：QTcpServer/QTcpSocket TCP 通信，QML ListView + 漂浮 Animation，页面退出自动断连

### 短版（空间不够用）

> **haha_player — C++/Qt/FFmpeg 音视频播放与直播系统**
>
> - 实现 FFmpeg 多线程点播播放器：demux/decode/render 队列解耦，音频时钟 A-V 同步，支持 seek、倍速、多音轨
> - 实现 RTMP 推流/拉流：DXGI 桌面 + WASAPI 麦克风 → H.264/AAC → RTMP；拉流复用点播链路
> - 修复 avformat 阻塞期 stop 崩溃（局部 context + sessionId + interrupt）；解决 DComp 覆盖 QML（独立 Window + detach 生命周期）
> - 自研 13 分类 Logger + ring buffer + QML 日志面板，`--quiet` 控制台静默

---

## 面试 1 分钟介绍

> 我做了个 C++ 音视频项目，叫 haha_player，点播加直播一体化，大概一万行代码。
>
> 点播这边实现了 FFmpeg 多线程播放器：一个线程读包、两个线程分别解视频和音频、还有一个线程渲染。中间用 packet queue 和 frame queue 解耦。同步是以音频时钟为主的，支持 seek、倍速和多音轨切换。
>
> 直播这边做了桌面采集加摄像头 PIP、麦克风采集、H.264 硬编码和 AAC 编码，然后 FLV 封装推 RTMP。观众端拉流其实是复用点播那一套播放链路。
>
> 比较有意思的是修了几个稳定性问题。一个是无推流时点播放返回会崩溃——根因是 avformat 打开期间 stop 并发释放了同一个 context，我改成用局部 context、sessionId 过滤回调。还有一个是 DirectComposition 原生层会把 QML 弹窗盖住，我改成了独立 Window。音频那边，静音如果直接丢包 AAC 会断流，改成写零值 PCM 保持 PTS 连续。
>
> 另外自研了一套日志系统，13 个分类加 ring buffer，有个独立 QML 日志窗口可以按类别和等级过滤，还有命令行静默模式。

---

## 面试 3 分钟介绍

> 我做的这个项目是一个点播播放加局域网直播系统，C++17、Qt 6、FFmpeg，跑在 Windows 上，总共一万行左右。
>
> **点播播放器**是我投入最多的部分。基于 FFmpeg 做了多线程模型：一个 demux 线程负责读包，分别推到视频和音频两个 packet queue；然后 video decoder 和 audio decoder 各自从 queue 取包解码，解码后再推到 frame queue；最后 render 线程和音频播放设备各自消费。这样 I/O、解码、渲染三者解耦，seek 和 stop 能通过 queue.abort() 快速唤醒阻塞线程。音视频同步是以音频时钟为主的——AudioPlayDevice 根据已写入播放设备的 PCM 字节数估算当前时间，视频帧跟这个时钟对齐，早了就等，晚了就丢。播放器支持 seek、暂停恢复、SoundTouch 倍速，还有多音轨扫描和切换，视频链路不中断。
>
> **直播推流**这边，桌面用 DXGI Desktop Duplication 采集，摄像头用 Media Foundation，两个在 swscale 里做 PIP 合成转 NV12。视频走 NVENC H.264 硬编码，麦克风用 WASAPI 采 float PCM 后走 FFmpeg AAC 编码，两边用 FLV 封装通过 LivePusher 推 RTMP 到 SRS 服务器。音频链路里做了 RMS/peak 计算、soft-knee noise gate 压底噪、gain 和 limiter 防爆音。另外本地预览是用 D3D11 加 DirectComposition 做的独立渲染。
>
> **直播观看**这块没有重写播放器，而是直接复用了点播的 VodController，RTMP URL 作为一种输入源，走同一套 demux/decode/render 链路。但这里暴露了一个稳定性问题：如果主播还没推流，`avformat_open_input` 会阻塞在等待连接，这时候用户点返回，`stopPlayVod` 并发释放正在被 open 操作的 AVFormatContext，直接崩溃。修复方法是用局部 context 在 open 线程里操作，成功后再通过 lambda invokeMethod 交还给 UI 线程的 m_formatCtx；stop 在 opening 阶段只设 abort 标志不释放资源；用 sessionId 过滤掉已经过期的线程回调。
>
> **DComp 层级问题**也挺典型的：DirectComposition 是独立于 Qt 的 DWM 合成层，QML 的 z-order 对它无效，所以日志弹窗会被视频预览盖住。我把日志从 Popup 改成了独立的 Qt.Tool Window，并且在页面退出前增加 releaseDComp，先断 DComp 再 pop 页面。
>
> **弹幕**是 TCP 通信，主播端 QTcpServer，观众端 QTcpSocket，数据是简单 JSON，QML 里做了 ListView 和漂浮 NumberAnimation。
>
> **日志系统**是自研的，Logger 是纯 C++ 不依赖 Qt，13 个分类加 ring buffer，有个 LogController 通过 QTimer 500ms 轮询，暴露给 QML 一个独立日志窗口，支持暂停、清空、等级过滤、分类过滤。
>
> 后续想做的：接入 RNNoise 音频降噪，上 SRS 做 WebRTC 低延迟输出，还有 D3D11 纹理共享做零拷贝推流。

---

## C++17 特性使用

| 特性 | 使用场景 |
|------|---------|
| `std::atomic<T>` + `memory_order` | 全项目 15+ 个状态标志（`m_isOpening`/`m_sessionId` 等）；DComp 路径 `acquire/release`，帧计数 `relaxed` 免锁读取 |
| `std::mutex` + `std::lock_guard` | 四个队列类、VideoDecode/AudioDecode mutex、SoundTouch mutex、AudioPlayDevice time mutex |
| `std::unique_lock` + `std::condition_variable` | AVPacketQueue / AVFrameQueue / AudioFrameQueue 的阻塞 `pop()` 和 `waitUntilBelow()` 背压唤醒 |
| `std::thread` | mainLoop / cameraLoop / audioLoop / decode_thread 多线程模型 |
| `std::shared_ptr<T>` | `m_sessionAbortFlag` — 4 个工作线程 + zombie 共同持有的存活栅栏，`use_count()` 判断所有线程退出 |
| `std::make_unique<T>` / `std::make_shared<T>` | `m_soundTouch`、`m_sessionAbortFlag` |
| lambda init-capture | `[this, gen = m_sessionId, openCtx]` — WatchCrash 核心修复，闭包传递 session 标识 + 局部 AVFormatContext |
| 内联成员初始化 | 全项目 atomic/bool/int 成员统一 `{默认值}` 初始化，避免构造函数遗漏 |
| `= default` | `IVideoRenderer::~IVideoRenderer() = default` 抽象接口 |
| `auto` 类型推导 | lambda 参数、迭代器、`dynamic_cast` 结果 |

面试可展开的点：

- **`memory_order_relaxed` 为什么够用**：帧计数（`audioBytesRead`/`audioPktsEncoded`）只有 stats 线程读取，不需要同步其他内存写入，`relaxed` 省掉 CPU 内存屏障开销
- **`shared_ptr<atomic<bool>>` 做存活栅栏**：`stopPlayVod` 重置主引用后 zombie 线程 `while (use_count() > 1) Sleep(10)` 等待所有工作线程 lambda 析构，再安全释放 FFmpeg 资源。比 `Sleep(200)` 竞态窗口更可靠
- **lambda init-capture 解决 sessionId 传递**：open 线程捕获 `gen = m_sessionId` 的当前值，回调时与 `m_openGeneration` 比较。`gen` 按值捕获不受后续 `m_sessionId++` 影响

---

## 面试问答

### 基础问题

**Q1：这个项目解决了什么问题？**
> 实现了点播播放 + 局域网直播一体化。点播侧：多线程播放器支持本地/网络播放、seek、倍速、多音轨；直播侧：低延迟桌面+摄像头 PIP 采集 RTMP 推流 + 拉流观看 + 弹幕。核心解决了稳定性问题（open 阶段崩溃、DComp 覆盖、静音断流）+ 可观测性（自研分类日志系统）。

**Q2：为什么用 RTMP？**
> RTMP 实现简单、生态成熟（SRS / nginx-rtmp 零配置即可运行）、延迟在局域网可接受（~2s）。WebRTC 需要额外信令/STUN/TURN。后续可升级 SRS 的 WebRTC 输出做更低延迟。

**Q3：RTMP 和 WebRTC 区别？**
> RTMP 基于 TCP，单向推流，延迟 1~3s，适合直播分发。WebRTC 基于 UDP，P2P 双向，延迟 <500ms，但需要信令服务器和 NAT 穿透。本局域网场景 RTMP 足够。

---

### 点播深挖

**Q4：点播播放器架构是什么？**
> 多线程模型：runDemux（读包）→ PacketQueue → runVideoDecode/runAudioDecode（解码）→ FrameQueue → runVideoRender/AudioPlayDevice（消费）。队列解耦生产消费，abort 机制用于 stop/seek 快速退出。

**Q5：为什么要拆 demux/decode/render 多线程？**
> demux 负责 I/O（磁盘/网络），decode 是 CPU/GPU 密集，render 需要按帧率节拍。拆开后 I/O 阻塞不卡解码，解码慢不卡渲染，三者在不同速率下各自缓冲。seek/stop 通过 queue.abort() 快速唤醒阻塞线程。

**Q6：AVPacket 和 AVFrame 区别？**
> AVPacket 是压缩数据（H.264 NAL 单元），AVFrame 是解码后的原始帧（YUV/NV12）。packet queue 缓存压缩数据（节约内存），frame queue 缓存解码帧（render 直接消费）。

**Q7：Seek 时为什么要清空队列和 flush codec？**
> Seek 前的旧 packet/frame 残留会导致画面回跳、时间戳错乱。解码器内部 DPB（参考帧缓冲）也缓存旧帧。清空队列 + `avcodec_flush_buffers` 彻底清除旧数据后从新位置重建同步。

**Q8：音视频同步为什么以音频为主？**
> 音频时钟最连续（每消费一个 sample 精确计时间）。视频帧按 PTS 转换为秒后与音频时钟比较：晚了就丢帧，早了就等待。人耳对音频间断比视频跳帧更敏感。

**Q9：音频时钟怎么计算？**
> AudioPlayDevice 根据已消费 / 已写入 QAudioSink 的 PCM 字节数，结合采样率估算 currentAudioTime（秒），减去设备内部缓冲的延迟补偿。

**Q10：视频快了 / 慢了怎么办？**
> 视频帧时间 < 音频时钟 → 等待（Sleep/yield）。视频帧时间 > 音频时钟 + 阈值 → 丢帧追赶。Seek 或倍速后重新校准基准。

**Q11：倍速播放怎么实现？**
> SoundTouch 处理音频 tempo（改变速度但尽量保持音调）。视频不单独变速，跟随音频时钟：音频消费快→时钟推进快→视频判定等待更短或丢帧。切入倍速时清空 SoundTouch 缓冲 + 预喂静音帧避免冷启动卡顿。

**Q12：多音轨切换怎么做？**
> AudioManager 扫描流信息 → 用户选择 → 切换时清空旧音频队列 → 释放旧解码器和 swr → 从新音轨 codecpar 重建 → 重置音频时钟（从当前播放位置继续）。视频链路不中断。

**Q13：点播和直播观看是什么关系？**
> 直播观看（LiveWatchRoomView）复用了点播 VodController 的全部链路。RTMP URL 作为输入源，走同一套 demux/decode/render。直播观看隐藏 seek/progress/speed，突出 Play/Stop/Back 和弹幕。WatchCrash 修复（局部 openCtx + sessionId）同时惠及点播网络 URL。

---

### 直播 / 采集 / 编码

**Q14：桌面怎么采集？**
> DXGI Desktop Duplication API：`IDXGIOutput1::DuplicateOutput` → `AcquireNextFrame` → 获取 `ID3D11Texture2D` → 复制到 CPU staging texture 读回 BGRA → swscale 转 NV12 送编码器。

**Q15：摄像头怎么采集？**
> Media Foundation：`IMFSourceReader` 异步回调，NV12 格式输出，独立线程运行，缓存到 `CamCache`，主线程合成时取最新帧。

**Q16：麦克风怎么采集？**
> WASAPI 共享模式：`IAudioClient` → `GetService(IAudioCaptureClient)` → `GetBuffer` 读取 float PCM。48000Hz 2ch 配置。

**Q17：为什么 Mic 静音不能直接丢包？**
> 丢弃音频包 → AAC 编码器收不到新帧 → 内部状态不连续 → 下一帧 PTS 跳跃 → 观众端音频 gap/杂音/A-V 漂移。正确做法：写 PCM 零值（静音帧），编码器正常产出 AAC 包，PTS 连续。

---

### 线程 / 生命周期

**Q18：无推流时返回为什么会崩溃？**
> `avformat_open_input(&m_formatCtx, ...)` 阻塞期直接操作成员指针。UI 线程 `stopPlayVod()` 将其放入 ZombieResources 异步释放，两个线程并发操作同一内存 → use-after-free。修复：open 线程用局部 context、成功后再交还主线程、opening 阶段 stop 只设 abort 标志、sessionId 过滤过期回调。

**Q19：你怎么做线程生命周期管理？**
> (1) sessionId/generation 防旧线程回调污染 (2) 状态机守卫防重入 (3) QML 退出前 clearRenderer → releaseDComp → stop → pop，onDestruction 兜底 (4) interrupt_callback + 超时防无限阻塞 (5) queue.abort() 唤醒阻塞在 pop 的线程。

**Q20：DComp 为什么会盖住 QML？**
> DComp 是独立于 Qt Quick 的原生窗口合成层，在 DWM 层面合成。QML z-order 只控制 Qt 场景图内部。解决：日志窗口用独立 `Window`（操作系统窗口管理），页面退出前显式 `releaseDComp()`。

---

### 日志 / 可观测性

**Q21：日志系统怎么设计？**
> Logger 纯 C++ 无 Qt 依赖：13 种 LogCategory + ring buffer（500 条，mutex 保护）。LogController（QObject + QTimer 500ms）从 ring buffer 拉取，支持 level/category 过滤，暴露 QVariantList 给 QML。LogWindow 独立 Window 显示。`--quiet`/`--no-stats` CLI 控制。

**Q22：项目还有什么不足？后续如何优化？**
> (1) 无 AI 降噪（RNNoise）(2) 无 WebRTC 低延迟方案 (3) GPU 零拷贝未实现（当前 CPU 读回）(4) 弱网自适应码率未做 (5) 移动端未移植。后续：接入 RNNoise、SRS WebRTC、D3D11 纹理共享零拷贝、iOS/Android 客户端。

---

## 简历风险点

**不要写的：**

| 不要说 | 原因 |
|--------|------|
| "高并发" | 单路推流，没有并发场景 |
| "分布式" | 单机局域网，无分布式架构 |
| "WebRTC 已完成" | 未实现，会引火烧身 |
| "RNNoise/AI 降噪已完成" | 未实现 |
| "零拷贝已完成" | 当前仍 CPU 读回，未实现纹理共享 |
| "精通 FFmpeg" | 用了常用 API，不是 FFmpeg 专家 |
| "商业级直播平台" | 个人项目，不是产品 |
| "支持 HTTPS" | 点播网络 URL 可能只测过 HTTP |
| "CUDA/CUVID 硬解" 作为核心能力 | 预留路径，不是主路径 |
| "跨平台 OpenGL 渲染" 写得像已适配 | OpenGL 是 fallback，主要在 Windows/DComp 上跑 |

---

## 后续优化方向

| 方向 | 描述 |
|------|------|
| 音频降噪 | 接入 RNNoise 或 WebRTC AudioProcessing |
| 零拷贝 | D3D11 shared texture NV12 免 CPU 读回 |
| SRS 升级 | 使用 SRS WebRTC 输出做更低延迟 |
| 弱网优化 | RTMP 方向做重连、缓冲与码率控制；WebRTC/RTP 方向可做 NACK/FEC |
| 移动端 | iOS（VideoToolbox/Metal）/ Android（MediaCodec/OpenGL ES） |
| 多路推流 | 多码率/多分辨率自适应输出 |
