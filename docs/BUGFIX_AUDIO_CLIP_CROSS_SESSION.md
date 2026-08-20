# BUGFIX: 音频 Seek Clip 状态跨 Session 泄漏导致 Reopen 后无声音

## 问题现象

任意倍速播放 → Seek → 自然 EOF → Reopen → 新 Session 只有首帧画面，无声音。

## 根因

`m_audioClipping` 和 `m_clipTargetSeconds` 是 VodController 成员变量，在 Seek Hook 中设置后，未在 Session 边界重置。

### 触发路径

```
旧 Session:
  1. 用户 Seek → SeekHooks::setAudioClipTargetUs(1496s)
     → m_audioClipping = true
     → m_clipTargetSeconds = 1496.0
  2. 自然 EOF → 从未有帧命中 clipTarget+0.5s
     → m_audioClipping 仍为 true  ← 泄漏!

新 Session:
  3. Reopen → gen=0, 首帧 PTS≈0
  4. Audio clipping 检查:
     audioPts(0) < clipTarget(1496) - 0.5 → TRUE
     → 每帧被丢弃 → 无 PCM 入队 → 无声音
```

### 代码位置

- 设置: `VodController.cpp` SeekHooks::setAudioClipTargetUs
- 检查: `VodAudioDecode.cpp` 行 311-318
- 缺失重置: `stopPlayVod()` / `startPlayVod()`

## 修复

两处重置（`VodController.cpp`）:

```cpp
// stopPlayVod() — 旧 Session 停止时
m_audioClipping.store(false, std::memory_order_relaxed);

// startPlayVod() — 新 Session 开始前
m_audioClipping.store(false, std::memory_order_relaxed);
m_clipTargetSeconds.store(0.0, std::memory_order_relaxed);
```

## 影响范围

- 全部倍速 (0.5x ~ 2.0x)
- Seek 后自然 EOF → Reopen
- 不影响正常 Stop → Reopen

## 诊断标志

异常 Session 中:
- `AUDIO_FIRST_RECEIVE_FRAME ret=0` ✅ (解码成功)
- `AUDIO_FIRST_FRAME_DECODED` ✅
- `AUDIO_FIRST_PCM_QUEUED` ❌ (被裁剪丢弃)
- `AV_SYNC_STABLE` ❌

正常 Session 中以上全部出现。

## 日期

2026-07-22
