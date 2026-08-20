# 排查报告：倍速 Seek 后 EOF 导致 Reopen 无声

## 一、问题描述

**现象：** 2.0x 倍速下 Seek 后播放至自然 EOF，重新打开同一文件或其他文件，新 Session 只显示首帧画面，无声音。

**复现率：** 100%（全倍速，1.0x ∼ 2.0x）。

## 二、第一步：缩小包围圈

### 2.1 阶段日志定位

在新 Session 的音频处理链各节点加入一次性诊断日志：

| 日志 | sid=1 (正常) | sid=3 (异常) |
|------|:-----------:|:-----------:|
| DEMUX_FIRST_AUDIO_PACKET_PUSH | ✅ | ✅ |
| AUDIO_DECODE_THREAD_ENTER | ✅ | ✅ |
| AUDIO_FIRST_PACKET_POP | ✅ | ✅ |
| AUDIO_FIRST_SEND_PACKET ret=0 | ✅ | ✅ |
| AUDIO_FIRST_RECEIVE_FRAME ret=0 | ✅ | ✅ |
| AUDIO_FIRST_FRAME_DECODED | ✅ | ✅ |
| AUDIO_FIRST_PCM_QUEUED | ✅ | **❌** |
| AV_SYNC_STABLE | ✅ | **❌** |

### 2.2 排除项

| 假设 | 证据 | 结论 |
|------|------|------|
| 旧 AVCodecContext 复用 | AUDIO_CODEC_SESSION_OPEN 地址不同 | **排除** |
| send_packet 返回 EOF | AUDIO_FIRST_SEND_PACKET ret=0 (OK) | **排除** |
| receive_frame 无输出 | AUDIO_FIRST_RECEIVE_FRAME ret=0 + AUDIO_FIRST_FRAME_DECODED | **排除** |
| PacketQueue 未恢复 | AUDIO_FIRST_PACKET_POP | **排除** |
| Demux 无音频输出 | DEMUX_FIRST_AUDIO_PACKET_PUSH | **排除** |
| 自然 EOF 是必需条件 | 显式 Stop 后 Reopen 正常 | **确认** |

### 2.3 断点定位

```
avcodec_receive_frame ✅ (解码成功)
  → swr_convert ✅ (重采样成功)
  → Session/Generation 校验 ✅ (gen=0 一致)
  → Audio clipping 检查 ❓ (此处断点)
```

## 三、第三步：定位根因代码

### 3.1 Clipping 检查逻辑 (VodAudioDecode.cpp:311-318)

```cpp
if (m_audioClipping) {
    if (frame->pts != AV_NOPTS_VALUE) {
        double audioPts = frame->pts * m_audioTimeBase;
        if (audioPts < m_clipTargetSeconds.load() - 0.5) {
            // 丢弃此帧
            diagClipDiscardedFrames++;
            delete[] out_buffer; av_frame_unref(frame); continue;
        }
    }
}
```

### 3.2 Clipping 状态设置 (VodController.cpp SeekHooks)

```cpp
void setAudioClipTargetUs(int64_t targetUs) override {
    c->m_clipTargetSeconds.store((double)(targetUs / AV_TIME_BASE));
    c->m_audioClipping.store(true);  // ← 旧 Session 中设置为 true
}
```

### 3.3 缺失重置位置

`m_audioClipping` 仅在 `processPCM` 中首个通过裁剪的 PCM 入队后置 false：

```cpp
if (m_audioClipping) {
    m_audioClipping = false;
}
```

但在 Session Stop/Reopen 路径中从未被重置。

## 四、根因确认

```
旧 Session: 2.0x Seek → setAudioClipTargetUs(1496s) → m_audioClipping = true
旧 Session: 自然 EOF → 从未命中 clipTarget → m_audioClipping 仍为 true（泄漏）

新 Session: gen=0, 首帧 PTS≈0
  → audioPts(0) < clipTarget(1496) - 0.5 → TRUE
  → 所有帧被丢弃 → 无 AudioPcmItem 入队 → 无声
```

## 五、修复

**文件：** `VodController.cpp`，两处：

```cpp
// stopPlayVod() — 旧 Session 停止时
m_audioClipping.store(false, std::memory_order_relaxed);

// startPlayVod() — 新 Session 开始前
m_audioClipping.store(false, std::memory_order_relaxed);
m_clipTargetSeconds.store(0.0, std::memory_order_relaxed);
```

## 六、经验教训

1. **每个 Session 级状态必须在 Stop 和 Open 两条路径上重置。** `m_audioClipping` / `m_clipTargetSeconds` 属于播放会话状态，不应跨 Session 存活。

2. **自然 EOF 路径的清理完整性需要单独验证。** 显式 Stop 会走完整的清理链路，但自然 EOF 后打开新文件可能绕过部分重置。本次问题只在自然 EOF (而非显式 Stop) 后触发。

3. **诊断日志应成对追踪。** DEMUX_FIRST → PACKET_POP → SEND → RECEIVE → FRAME → PCM 的链式诊断可快速缩小断点范围。

## 七、日期

2026-07-22
