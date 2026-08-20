# haha_player — 问题排查与修复记录

> Phase 17A ~ 17C，2026-07

---

## 1. 音频削顶爆音（Phase 17A-1）

### 现象

打开视频后声音严重失真、爆音，全是 `±32767` 满幅削顶。

### 根因

`AudioManager::applyGain()` 用第一帧的 RMS 计算全局增益。首帧 peak=82（int16），RMS≈0.0008，公式 `m_gain = 0.1 / (rms + 0.001)` 算出 **~52x 增益**。后续正常帧（peak ~15000）经过 52x 放大直接饱和。

```
帧1: peak=82  → gain=52x → 无害（都太小）
帧2: peak=5636  → ×52 → 293072 → clamp 到 32767
帧5: peak=15971 → ×52 → 830000 → clamp 到 32767（92% 样本被削）
```

### 修复

`applyGain()` 绕过自动增益：`const float appliedGain = 1.0f`。

**当前状态**：`m_gain` 计算仍在跑但结果不用。原算法本质是单帧峰值自动增益，首帧静音段锁定过高值。

**后续**：需改为多帧统计窗口 + gain 上限 + 防削顶。

### 涉及文件

`AudioManager.cpp`

---

## 2. Seek 后音画不同步（Phase 17B-2）

### 现象

Seek 到 340s 后，首帧 PCM PTS=336.5s，但 audioClock=340s，A-V diff ≈ -3.5s 持续数秒。

### 根因

`m_audioClipping=true` 在 Seek 分支**顶部**设置（`Sleep(30)` 之前），而旧解码器帧在这 30ms 内被解码并通过裁剪检查，在 `processPCM()` 中清除了 `m_audioClipping`。真正 Seek 后的新帧不再被裁剪。

```
时序错误:
  Demux: m_audioClipping=true   ← 太早
  Demux: Sleep(30)              ← 解码器继续产出旧帧
  AudioDec: 旧帧 PTS=1004s >= 新阈值 281.5s → KEEP → 清除 clipping
  Demux: avformat_seek_file     ← 真正 seek
  → 新帧不再被裁剪，早期 PCM 直接播放
```

### 修复

1. **`m_audioClipping` 移到 Seek 成功后、释放状态前**

```text
avformat_seek_file 成功
→ m_clipTargetSeconds = target
→ m_audioClipping = true
→ m_seekFlushing = false  ← 最后释放
→ m_isSeeking = false
```

2. **新增 `m_seekEpoch`**：每次有效 Seek 递增，AudioDecode/VideoDecode 在 pop Packet 时捕获 epoch，push 帧前比对 epoch 不一致则丢弃。

3. **VideoDecode seek guard**：`m_isSeeking || m_seekFlushing || epoch mismatch` → 丢弃帧。

4. **VideoRender seek guard**：Queue pop 前检查 seek 状态，暂停消费。

### 涉及文件

`VodController.h`, `VodDemux.cpp`, `VodAudioDecode.cpp`, `VodDecode.cpp`, `VodRender.cpp`

---

## 3. 倍速不生效（Phase 17C）

### 现象

切换到 1.5x/2.0x 后播放速度不变，且音画不同步。

### 根因

```cpp
// VodAudioDecode.cpp — 线程入口
bool useST = (m_speedPercent.load() != 100);  // 一次性捕获，永不更新
```

倍速切换后 `m_speedPercent` 变为 150/200，但 `useST` 永远是初始值 `false`（1.0x 启动时捕获）。PCM 始终走非 SoundTouch 路径（原速），但 `AudioPlayDevice::readData()` 的时钟公式 `* m_speed` 已按新速度推进 → 时钟比实际音频快 → 画面提前 → A-V 偏移。

### 修复

`useST` 从线程级变量改为每次调用 `processPCM` 时读取 `m_speedPercent`。

```diff
- bool useST = (m_speedPercent.load() != 100);  // 捕获一次

+ // processPCM lambda 内:
+ bool useST = (m_speedPercent.load() != 100);  // 每次读取
```

### 涉及文件

`VodAudioDecode.cpp`（1 行改动）

---

## 4. 播放中暂停状态偶发残留（Phase 17A-2 Step 2.2）

### 现象

Pause/Resume 状态在 VodController 和 PlayerCore 之间可能存在不一致。

### 根因

架构拆分前 `m_isPaused` 只在 Controller 中，拆分后新增 Core 的 `m_paused`，形成双状态源。

### 修复

- `m_paused` 只在 `PlayerCore` 中有（`atomic<bool>`）
- VodController 删除 `m_isPaused`，全部改为 `m_core->isPaused()`
- `requestPause()/requestResume()` 在生命周期锁内校验 state==Active
- `requestStop()` 锁内重置 `m_paused=false`
- QML 信号通过 `onPausedChanged` 回调以 `Qt::QueuedConnection` 转发

### 涉及文件

`PlayerCore.h/.cpp`, `VodController.h/.cpp`, `VodDemux.cpp`, `VodDecode.cpp`, `VodAudioDecode.cpp`, `VodRender.cpp`

---

## 5. 启动爆音 / QAudioSink Underrun（排查过程）

### 现象

打开视频瞬间爆音。

### 排查结论

QAudioSink 在音频解码线程产出首批 PCM 前已启动 → `readData()` 返回 0 → WASAPI underrun → 首帧 PCM 到达时跳变。

### 当前状态

未修复——加入了 `AUDIO_UNDERRUN` 限频日志（首次 + 每 5s + 恢复汇总），用于监控。实际产生爆音的场景较少（首帧 peak=82，与静音差距小），加上 `appliedGain=1.0` 后削顶问题已解除。

---

## 6. PlayerCore 架构拆分（Phase 17A-2）

### Step 1：骨架

`PlayerCore` 作为纯 C++ 类（无 Qt 头文件），VodController 通过 `unique_ptr` 持有。零行为变化。

### Step 2.1：生命周期状态

| PlayerState | 含义 |
|-------------|------|
| Idle | 无活动 Session |
| Opening | 正在 Open FFmpeg |
| Active | 播放资源已就绪 |
| Stopping | 正在清理 |
| Error | Open 失败 |

- SessionId 由 `m_lifecycleMutex` 保护，`beginOpen()` 原子递增
- `requestStop()` 立即失效 session（`++m_sessionId`）
- `completeOpen/failOpen` 同时校验 state + sid
- 状态回调在锁外触发

### Step 2.2：暂停状态

- `m_paused`（atomic），`requestPause/Resume` 锁内校验
- `beginOpen/requestStop/failOpen` 重置 `m_paused=false`
- 四个工作线程读取 `m_core->isPaused()`

---

## 7. 诊断日志收敛

### 保留

| 日志 | 级别 | 频率 |
|------|------|------|
| `CORE_BEGIN_OPEN/COMPLETE_OPEN/FAIL_OPEN/REQUEST_STOP/MARK_STOPPED` | Info | 生命周期每次 1 条 |
| `SEEK_REQUEST` | Info | 每次用户 Seek 1 条 |
| `SEEK_EXECUTED` | Info | 每次实际执行 Seek 1 条 |
| `AV_SYNC_STABLE` | Info | 每次 Seek 后 1 条（连续 10 帧 diff≤0.5s） |
| `AV_SYNC_NOT_STABLE` | Warn | 5s/150 帧未稳定 1 条 |
| `AUDIO_UNDERRUN` | Warn | 首次 + 每 5s + 恢复汇总 |

### 删除

约 300 行逐帧/逐包/逐 PCM 诊断日志（`PCM#`、`SYNC#`、`FIRST_*`、`AUDIO_CLIP#`、`applyGain#`、`readData#` 等）。

---

## 当前已知问题

| 问题 | 优先级 | 状态 |
|------|--------|------|
| `m_gain` 计算每帧运行但不使用 | 低 | 待清理 |
| 偶发 `relative=0` Seek 自请求 | 低 | 待定位 |
| HEVC Seek 后参考帧 `POC/RPS` 警告 | 低 | FFmpeg 内部，不影响播放 |
| 0.5x 音频轻微落后 | 低 | 待排查 |
| 音频 underrun 首次爆音 | 低 | 有监控，低频 |
| 自动增益首帧锁定过高增益 | 中 | 绕过但未修复算法 |
