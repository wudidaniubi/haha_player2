# 直播推流端类图 (Phase 1: RTMP)

```
┌─────────────────────────────────────────────────────────┐
│                    LiveController                       │
│  startLive(url) / stopLive() / switchSource()          │
│  FSM: IDLE → PREVIEW → STREAMING → STOPPING            │
│  持有所有子模块的指针，类似 VodController 的协调角色      │
└──────┬──────┬──────┬──────┬──────┬─────────────────────┘
       │      │      │      │      │
       ▼      ▼      ▼      ▼      ▼
┌──────────┐ ┌──────────┐ ┌──────────┐ ┌──────────┐ ┌──────────┐
│AudioCapt│ │IVideoSrc │ │LiveComp  │ │LiveEncod │ │LivePusher│
│ 麦克风    │ │ (接口)   │ │ D3D11    │ │ NVENC    │ │ RTMP     │
│ WASAPI   │ │ start()  │ │合成+预览  │ │ avcodec  │ │ avio     │
│          │ │ stop()   │ │          │ │          │ │          │
│ PCM→AAC  │ │ get()-   │ │          │ │          │ │          │
│          │ │ Frame    │ │          │ │          │ │          │
└──────────┘ └──┬───┬───┘ └──────────┘ └──────────┘ └──────────┘
                │   │
       ┌────────┘   └────────┐
       ▼                     ▼
┌──────────────┐  ┌──────────────┐  ┌──────────────┐
│DesktopCapture│  │CameraCapture │  │ ImageSource  │
│DXGI Desktop  │  │MF dshow      │  │水印/Logo/文字 │
│Dup           │  │NV12/YUY2     │  │Bitmap/Font   │
│D3D11 Texture │  │D3D11 Texture │  │D3D11 Texture │
└──────────────┘  └──────────────┘  └──────────────┘

┌─────────────────────────────────────────────────────────┐
│  IVideoSource (策略模式, 跟 IVideoRenderer 对称)          │
├─────────────────────────────────────────────────────────┤
│  + start() : bool                                       │
│  + stop()                                               │
│  + getFrame(VideoFrame& out) : bool  // 阻塞, 60fps     │
│  + width() / height()                                   │
│  + setRegion(x, y, w, h)  // 裁剪                        │
├─────────────────────────────────────────────────────────┤
│  struct VideoFrame {                                    │
│      ID3D11Texture2D* texture;  // GPU 路径              │
│      uint8_t*         data;     // CPU 路径              │
│      int64_t          pts;                               │
│      int              format;   // NV12/YUY2/RGBA        │
│  };                                                     │
└─────────────────────────────────────────────────────────┘

┌─────────────────────────────────────────────────────────┐
│  LiveCompositor (D3D11 合成, 共享渲染设备)               │
├─────────────────────────────────────────────────────────┤
│  - m_device : ID3D11Device*  (从 D3D11Renderer 借)      │
│  - m_sources : vector<IVideoSource*>                    │
│  - m_outputTex : ID3D11Texture2D*  // NV12 输出          │
├─────────────────────────────────────────────────────────┤
│  + addSource(src, layout)  // layout: 坐标/zOrder        │
│  + removeSource(src)                                    │
│  + composite() → ID3D11Texture2D*                       │
│  - drawDesktop()                                        │
│  - drawPip()         // 画中画                           │
│  - drawOverlay()     // 水印                              │
└─────────────────────────────────────────────────────────┘

┌─────────────────────────────────────────────────────────┐
│  LiveEncoder (NVENC 硬编码)                              │
├─────────────────────────────────────────────────────────┤
│  - m_videoCtx : AVCodecContext*  // h264_nvenc          │
│  - m_audioCtx : AVCodecContext*  // aac                 │
│  - m_hwDev    : AVBufferRef*     // CUDA context         │
│  - m_swrCtx   : SwrContext*                              │
├─────────────────────────────────────────────────────────┤
│  + openVideo(w, h, fps, bitrate)                        │
│  + openAudio(sampleRate, channels)                      │
│  + encodeVideo(frame: VideoFrame) → AVPacket*           │
│  + encodeAudio(pcm, samples) → AVPacket*                │
│  - sendFrame() / receivePacket()                        │
└─────────────────────────────────────────────────────────┘

┌─────────────────────────────────────────────────────────┐
│  LivePusher (RTMP 推流)                                  │
├─────────────────────────────────────────────────────────┤
│  - m_fmtCtx : AVFormatContext*   // flv muxer           │
│  - m_url    : string             // rtmp://...          │
│  - m_videoStream / m_audioStream : int                  │
├─────────────────────────────────────────────────────────┤
│  + open(url)                                            │
│  + pushVideo(pkt: AVPacket*)                            │
│  + pushAudio(pkt: AVPacket*)                            │
│  + close()                                              │
└─────────────────────────────────────────────────────────┘
```

## 数据流

```
[桌面] ──┐
[摄像头] ─┼→ IVideoSource::getFrame()
[水印]  ──┘      │
                  ▼ VideoFrame (GPU D3D11 Texture)
          LiveCompositor::composite()
                  │
                  ▼ NV12 Texture (GPU)
          LiveEncoder::encodeVideo()  ──→ AVPacket*
                  │                         │
[麦克风]→ PCM → LiveEncoder::encodeAudio() ─┘
                                         │
                                  LivePusher::push()
                                         │
                                  FLV muxer → RTMP → SRS
```

## FSM 状态机

```
  IDLE ──(start)──→ PREVIEW ──(push)──→ STREAMING
    ▲                  │                    │
    │                  │                    │
    └──(stop)──────────┴──(stop)───────────┘
```

## 与现有点播共享

| 组件 | 文件 | 共享方式 |
|------|------|---------|
| 线程安全队列 | AVPacketQueue / AVFrameQueue / AudioFrameQueue | 复用 |
| FSM 原子标志 | atomic&lt;bool&gt; 模式 | 复用模式，新对象 |
| D3D11 Device | D3D11Renderer::device() | 传入 LiveCompositor |
| 音频设备 | AudioPlayDevice / QAudioSink | 复用 |
| CUDA context | AV_HWDEVICE_TYPE_CUDA | 共享 |
| IVideoSource 接口 | 新建 | 与 IVideoRenderer 对称设计 |

## 新增文件 (Phase 1 RTMP)

| 文件 | 预估行数 |
|------|---------|
| `IVideoSource.h` | 30 |
| `DesktopCapture.h/cpp` | 80 |
| `CameraCapture.h/cpp` | 80 |
| `ImageSource.h/cpp` | 60 |
| `LiveCompositor.h/cpp` | 150 |
| `LiveEncoder.h/cpp` | 150 |
| `LivePusher.h/cpp` | 80 |
| `LiveController.h/cpp` | 200 |
| **合计** | **~830** |
