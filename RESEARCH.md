# 预研文档：零拷贝优化 & WebRTC 接入

> 当前状态：RTMP 推流/拉流 + 弹幕 + 本地预览 全链路已完成

---

## 第一部分：零拷贝优化（Phase 17）

### 1.1 当前数据路径（推流端）

```
DesktopCaptureDXGI (GPU D3D11 Texture)
    │  AcquireNextFrame → GPU 桌面纹理
    │  CopyResource → staging texture
    │  Map + memcpy → CPU BGRA buffer        ← CPU 拷贝 #1 (GPU→CPU, ~16MB/帧)
    ▼
  BGRA uint8_t* (CPU)
    │  sws_scale BGRA→NV12                   ← CPU 拷贝 #2 (格式转换, ~9.6MB/帧)
    ▼
  mainNv12 AVFrame (CPU NV12)
    │  Camera NV12 → sws_scale → pipNv12     ← CPU 拷贝 #3 (缩放)
    │  overlayNV12 memcpy pip→main           ← CPU 拷贝 #4 (PIP 合成)
    ▼
  mainNv12 (CPU NV12, 合成完成)
    │
    ├──► h264_nvenc encode                   ← 驱动层 CPU→GPU 拷贝
    │       ↓
    │    H264 AVPacket → LivePusher → RTMP
    │
    └──► updateFrameNV12 → 预览内部 buffer   ← CPU 拷贝 #5
```

### 1.2 CPU 拷贝清单

| # | 位置 | 描述 | 代价 |
|---|------|------|------|
| 1 | `DesktopCaptureDXGI::getFrame` | D3D11 纹理 → CPU BGRA buffer | **最高** (2560×1600×4B×30fps ≈ 460MB/s) |
| 2 | `sws_scale` BGRA→NV12 | CPU 像素格式转换 | 高 |
| 3 | `sws_scale` Camera NV12→pip | CPU 缩放 | 中 |
| 4 | `overlayNV12` memcpy | CPU PIP 合成 | 低 |
| 5 | `updateFrameNV12` | 预览拷贝 | 中 |

**合计：每帧约 16MB(BGRA) + 9.6MB(NV12) + 1.8MB(PIP) × 30fps ≈ 820MB/s CPU 拷贝带宽**

### 1.3 观看端数据路径

```
RTMP → avformat_open_input → av_read_frame → avcodec_send_packet
    ↓
  D3D11VA 硬解 (GPU NV12 texture)
    ↓
  av_hwframe_transfer_data → CPU YUV420P     ← GPU→CPU 拷贝
    ↓
  IVideoRenderer::updateFrame() → QML
```

### 1.4 零拷贝优先级

| 阶段 | 内容 | 收益 | 风险 |
|------|------|------|------|
| **17B** | 桌面采集→NVENC GPU 零拷贝 | 消除拷贝 #1,#2；CPU 占用降 60%+ | 中 |
| **17C** | 观看端 D3D11VA→渲染零拷贝（`updateFrameNative` 已预留） | 消除观看端 GPU→CPU | 低 |
| **17D** | 本地预览零拷贝（D3D11Renderer DComp 路径） | 消除拷贝 #5 | 低 |

### 1.5 17B 目标架构

```
Desktop Duplication D3D11 Texture (GPU BGRA)
    ↓  D3D11 Video Processor 或 Pixel Shader
  D3D11 Texture (GPU NV12)
    ↓  NV_ENC_INPUT_RESOURCE_D3D11
  h264_nvenc (GPU direct)
    ↓
  H264 AVPacket → LivePusher → RTMP

PIP: 先降级为 CPU overlay → 后续 GPU shader 合成
```

**关键改动：**

1. `DesktopCaptureDXGI` 新增 `getGPUTexture()` 暴露 `ID3D11Texture2D*`
2. 新增 `D3D11NV12Converter`：BGRA→NV12 GPU 转换（VideoProcessor 或 compute shader）
3. `VideoEncoderH264`：注册 CUDA/D3D11VA hw_frames_ctx，接受 `AV_PIX_FMT_D3D11`

---

## 第二部分：WebRTC 接入（Phase 18）

### 2.1 延迟对比

| 协议 | 端到端延迟 | 当前状态 |
|------|-----------|---------|
| **RTMP** | 1-3s | ✅ 已实现 |
| **WebRTC** | **150-400ms** | 待接入 |
| HLS | 3-10s | 未做 |

### 2.2 SRS 方案

当前 nginx-rtmp → 替换为 **SRS (Simple Realtime Server)**：

```
当前:  DesktopPipAVLiveTest → RTMP → nginx-rtmp → ffplay (RTMP)
SRS:   DesktopPipAVLiveTest → RTMP → SRS ─┬─► RTMP (ffplay)
                                          └─► WebRTC (浏览器)
```

**主播端推流代码零改动。** SRS 自动将 RTMP 桥接为 WebRTC。

#### SRS 配置

```nginx
listen              1935;
max_connections     1000;

http_server { enabled on; listen 8080; }

http_api { enabled on; listen 1985; }

rtc_server {
    enabled on;
    listen 8000;
    candidate $CANDIDATE;
}

vhost __defaultVhost__ {
    tcp_nodelay on;
    min_latency on;

    rtc {
        enabled     on;
        rtmp_to_rtc on;
    }
}
```

#### 浏览器播放

```html
<video id="v" autoplay playsinline></video>
<script>
const pc = new RTCPeerConnection();
pc.addTransceiver('video', { direction: 'recvonly' });
pc.addTransceiver('audio', { direction: 'recvonly' });

const url = 'http://localhost:1985/rtc/v1/whep/?app=live&stream=test';
const offer = await pc.createOffer();
await pc.setLocalDescription(offer);

const resp = await fetch(url, {
    method: 'POST',
    headers: { 'Content-Type': 'application/sdp' },
    body: pc.localDescription.sdp
});
await pc.setRemoteDescription({
    type: 'answer', sdp: await resp.text()
});

pc.ontrack = e => document.getElementById('v').srcObject = e.streams[0];
</script>
```

### 2.3 接入路线

| 阶段 | 内容 | 工作量 | 效果 |
|------|------|--------|------|
| **18B** | SRS 替换 nginx-rtmp | 低（换二进制 + 配置） | RTMP+WebRTC 双输出 |
| **18C** | 浏览器 WHEP 播放页面 | 低（单 HTML 文件） | 手机/平板/任何浏览器观看 |
| **18D** | Qt 客户端 WebRTC 拉流 | 高（libwebrtc/GStreamer） | Qt 端延迟降到 200ms |

### 2.4 当前最低改动接入（推荐）

```
Phase 18B: 下载 SRS → 替换 nginx-rtmp → 验证 RTMP 仍正常
Phase 18C: 加一个 HTML 页面 → 浏览器拉流 → 验证延迟 <500ms
```

**主播端 C++ 代码一行不改。**

---

## 第三部分：建议实施顺序

| 顺序 | 阶段 | 预计工时 |
|------|------|---------|
| 1 | Phase 18B SRS 替换 | 半天 |
| 2 | Phase 18C 浏览器 WHEP | 半天 |
| 3 | Phase 17B GPU 零拷贝 | 3-5 天 |
| 4 | Phase 17C 观看端零拷贝 | 1 天 |
| 5 | Phase 17D 预览零拷贝 | 1 天 |
| 6 | Phase 18D Qt WebRTC 拉流 | 按需 |

> 最后更新：2026-07
