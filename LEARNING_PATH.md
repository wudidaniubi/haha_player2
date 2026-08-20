# Haha Player 学习路线

> 如何向别人讲清楚这个项目：一条从零到 HDR 视频播放器的技术路线。

---

## 一、一句话讲清楚这个项目

一个支持 4K HDR 视频播放的 Qt Quick 播放器，用 DirectComposition + D3D11 做 HDR 渲染，OpenGL 做 SDR 兼容，FFmpeg 做 GPU 硬解。

---

## 二、按技术栈分层讲

### 第 1 层：Qt Quick 前端（UI 入门）

**你做了什么：**
- QML 写界面：播放器页面、主页、登录页
- C++ 侧注册 `IVideoRenderer` 到 QML：`qmlRegisterType<D3D11Renderer>("AppPlayer", 1, 0, "VideoRenderer")`
- QQmlApplicationEngine 加载 QML，双向绑定 C++ 属性到 UI

**要理解的关键概念：**
- QML 怎么调 C++：`Q_INVOKABLE` 方法 / `signals` + `Connections` / `Q_PROPERTY` 绑定
- `QQuickItem` 的生命周期：构造 → `windowChanged` → `updatePaintNode` → 析构
- `QQuickFramebufferObject` 怎么把 OpenGL 渲染塞进 SceneGraph（`Renderer::render()` → FBO → QSGNode）

**代码对应：**
| 做什么 | 看哪个文件 | 关键行 |
|--------|-----------|--------|
| 主入口 + 渲染器注册 | `main.cpp` | `qmlRegisterType<D3D11Renderer>` |
| QML 播放器页面 + Controls 信号 | `VodPlayerView.qml` | `VideoRenderer { }` + `Connections { target: VodController }` |
| C++ → QML 通信 | `VodController.h` | `signals: durationReady(int)`, `positionChanged(int)` |
| C++ Item → QML 注册 | `D3D11Renderer.h` | `class D3D11Renderer : public QQuickItem, public IVideoRenderer` |

---

### 第 2 层：FFmpeg 解码管线（音视频基础）

**你做了什么：**
- `avformat_open_input` 打开 MP4/MKV → 找到视频/音频流 → `avcodec_find_decoder` + GPU 硬解
- 拆出 5 个线程：Demux / V-Decode / V-Render / A-Decode / A-Render
- 队列系统：AVPacketQueue → AVPacket → 解码 → AVFrameQueue → 渲染

**要理解的关键概念：**
- 容器 (MP4/MKV) vs 编码 (H.265/HEVC) vs 像素格式 (P010/YUV420P)
- PTS/DTS 时间戳 — 为什么需要它们，怎么用 `time_base` 算实际秒数
- YUV420P vs P010 — 为什么 10-bit HDR 用 P010 而不是 YUV420P
- GPU 硬解 vs CPU 软解 — cuvid/NVDEC 的优缺点

**代码对应：**
| 做什么 | 看哪个文件 | 关键行 |
|--------|-----------|--------|
| 解码调度 + 线程管理 | `VodController.cpp` | `runDemux()`, `runVideoDecode()`, `runAudioDecode()` |
| 队列定义 | `AVPacketQueue.h`, `AVFrameQueue.h` | `push()` / `pop()` / `abort()` |
| GPU 硬解初始化 | `VodController.cpp` → `finishStartPlayVod()` | `avcodec_find_decoder_by_name("hevc_cuvid")` |

---

### 第 3 层：策略模式渲染架构（设计模式）

**你做了什么：**
- 抽象接口 `IVideoRenderer` → 两个实现类，编译期 `#ifdef _MSC_VER` 选哪个
- MSVC Kit → D3D11 + DirectComposition (HDR)
- MinGW Kit → OpenGL + QQuickFramebufferObject (SDR)

**要理解的关键概念：**
- 策略模式是什么，怎么用纯虚接口实现
- 编译期多态 (`#ifdef`) vs 运行时多态 (`virtual`) 的区别
- `ComPtr<ID3D11Device>` vs `QOpenGLFunctions` — COM 和 Qt 两种资源管理模式

**代码对应：**
| 做什么 | 看哪个文件 | 关键行 |
|--------|-----------|--------|
| 抽象接口 | `IVideoRenderer.h` | `virtual void updateFrame(...) = 0` |
| D3D11 实现 | `D3D11Renderer.cpp` | `class D3D11Renderer : public QQuickItem, public IVideoRenderer` |
| OpenGL 实现 | `VideoRenderItem.cpp` | `class VideoRenderItem : public QQuickFramebufferObject, public IVideoRenderer` |
| 编译期选择 | `main.cpp` | `#ifdef _MSC_VER` |

---

### 第 4 层：D3D11 渲染管线（GPU 编程入门）

**你做了什么：**
- `D3D11CreateDevice` → 写 HLSL shader → 创建 Y/U/V 纹理 → 常量缓冲区 → Draw
- 零拷贝渲染：GPU 渲染结果直接留在显存中，不经 CPU 回读

**零拷贝实现细节：**
```
渲染线程                           DWM 合成器
┌──────────────────┐              ┌──────────────┐
│ D3D11 Draw →     │              │              │
│   SwapChain      │──SetContent─→│ DComp Visual │
│   Buffer (显存)   │   (GPU指针)  │   (读同一显存) │
│                  │              │   → 屏幕输出  │
└──────────────────┘              └──────────────┘

关键：SetContent(m_swap.Get()) 传的是纹理指针，不是数据拷贝
DWM 直接从同一块显存读取合成，全程零 CPU 参与
```

**为什么不用 CPU 回读方案：**
```
被放弃的方案:  CopyResource → Map(CPU) → QImage → createTextureFromImage → QSGTexture
                ↑ 4K 帧耗时 30-50ms，GUI 线程冻死
当前方案:      Draw → SwapChain → DComp SetContent
                ↑ <1ms，纯 GPU 侧操作，不碰 CPU
```

**要理解的关键概念：**
- GPU 管线：IA → VS → RS → PS → OM（每一步干什么）
- 纹理格式：`R8_UNORM` (单通道 8-bit) → 为什么 Y/U/V 各用一个 R8
- 采样器 (Sampler)：`LINEAR + CLAMP` 的作用
- 常量缓冲区 (Constant Buffer)：怎么把 C++ 的矩阵传进 shader
- HLSL `float3x3` 的 padding 问题 — 为什么要用 `float4 mCol[3]` 而不是 `float3x3`
- **零拷贝** — GPU→DWM 直通，没有 CPU 中转。对比传统方案：Draw→Readback→QImage→Upload 的两次显存穿越

**代码对应：**
| 做什么 | 看哪个文件 | 关键行 |
|--------|-----------|--------|
| 设备初始化 | `D3D11Renderer.cpp` → `initD3D11()` | D3D11CreateDevice → CreateSwapChainForComposition |
| Shader 编译 | `D3D11Renderer.cpp` | D3DCompile(g_ps, ...) → CreatePixelShader |
| 纹理上传 | `D3D11Renderer.cpp` → `render()` | CreateTexture2D + UpdateSubresource |
| CB 填充 | `D3D11Renderer.cpp` → `render()` | `float cbData[16]` → UpdateSubresource |

---

### 第 5 层：HDR 色彩科学（图形学核心）

**你做了什么：**
- BT.2020 YCbCr → RGB 矩阵转换
- ST.2084 PQ EOTF 解码（PQ → 线性光）
- scRGB 色彩空间输出（R16G16B16A16_FLOAT）

**要理解的关键概念：**
- **YUV 和 RGB 的关系** — 为什么视频用 YUV 而显示器用 RGB
- **BT.709 vs BT.2020** — 色域的区别，矩阵系数怎么算
- **PQ (ST.2084) 曲线** — 为什么 HDR 不用 Gamma 而用 PQ
- **scRGB vs HDR10** — 线性浮点 vs 10-bit UNORM 的区别
- **色调映射** — 怎么把 10000 nit 的 HDR 内容显示在 600 nit 的显示器上

**代码对应：**
| 做什么 | 看哪个文件 | 关键行 |
|--------|-----------|--------|
| BT.2020 矩阵 | `D3D11Renderer.cpp` → `render()` | `cbData[0]=1.164f; cbData[2]=1.4746f` |
| PQ EOTF | `D3D11Renderer.cpp` → PS | `float3 pq2lin(float3 x)` |
| scRGB 输出 | `D3D11Renderer.cpp` → PS | `return float4(lin, 1.0)` |

---

### 第 6 层：DirectComposition 合成器（Windows 图形栈底层）

**你做了什么：**
- 替代子 HWND → 用 DComp Visual 把 scRGB SwapChain 挂到 Qt 窗口上
- DWM 在合成层分别处理 SDR UI 和 HDR 视频

**要理解的关键概念：**
- DWM (Desktop Window Manager) 是怎么合成所有窗口的
- Visual Tree 的概念 — 为什么它跟 HWND 树是两套系统
- 子 HWND 方案的致命缺陷：Z-order 不可控 + scRGB 子窗口黑屏
- DirectComposition 怎么解决这两个问题
- DComp 的零拷贝原理：Visual → SwapChain 的 `SetContent` 传的是 GPU 纹理句柄，DWM 在同一 GPU 上读，纯显存内操作

**代码对应：**
| 做什么 | 看哪个文件 | 关键行 |
|--------|-----------|--------|
| DComp 设备创建 | `D3D11Renderer.cpp` → `initD3D11()` | DCompositionCreateDevice |
| Visual 树构建 | `D3D11Renderer.cpp` → `initD3D11()` | CreateVisual → SetContent → SetRoot |
| 窗口绑定 | `D3D11Renderer.cpp` → `initD3D11()` | CreateTargetForHwnd(qtHwnd, FALSE) |
| 位置同步 | `D3D11Renderer.cpp` → `updateVisualPos()` | SetOffsetX/SetOffsetY + ResizeBuffers |

---

### 第 7 层：多线程架构（并发编程）

**你做了什么：**
- 5 个解码线程 + 1 个 GUI 线程 + D3D11 渲染在解码线程上
- `std::atomic<bool>` 解决渲染线程抢跑问题
- `std::mutex` 保护 YUV 帧数据
- `condition_variable` 做队列 notify/wait

**要理解的关键概念：**
- `bool` 跨线程无同步的可见性问题 → 为什么需要 `atomic`
- `memory_order_acquire/release` — 不只是原子性，还要保证 happens-before
- `std::lock_guard` vs `std::unique_lock` — RAII 风格锁管理
- Windows 消息泵 vs 工作线程 — 为什么 D3D11 设备必须主线程创建

**代码对应：**
| 做什么 | 看哪个文件 | 关键行 |
|--------|-----------|--------|
| 线程安全标志 | `D3D11Renderer.h` | `std::atomic<bool> m_ready` |
| acquire/release | `D3D11Renderer.cpp` | `m_ready.load(acquire)` / `m_ready.store(release)` |
| 帧数据锁 | `D3D11Renderer.cpp` → `updateFrame()` | `std::lock_guard<std::mutex> lock(m_mutex)` |
| 队列通知 | `AVPacketQueue.h` | `m_cond.notify_one()` |

---

### 第 8 层：冲水管道与 FSM 状态机（管线控制）

**问题：播放到结尾卡死崩溃为什么一定要解决？**

播放器是一个**流水线**：Demux → Decode → Render。每一环通过队列连接。
当源文件读到末尾（EOF），必须有一个机制让整条流水线**优雅排空**而非突然掐断。

**你做了什么：**
- 定义哨兵标记 `s_flushPktMarker` 和 `s_flushFrMarker`，在队列中传递 EOF 信号
- Demux 遇 EOF 后塞冲水包入队，然后休眠等待 Seek 或 Stop
- Decode 收到冲水包后调 `avcodec_send_packet(nullptr)` 触发解码器排水
- 排水取出缓存帧 → 塞冲水帧到帧队列 → Decode 回到 pop() 阻塞
- Render 收到冲水帧 → 调用 `onPlaybackEOF` 通知主线程进入暂停态 → 回到 pop() 阻塞
- Seek 唤醒休眠的 Demux → 复位所有标志 → 从新位置继续播放
- Stop 时 abort 所有队列 → 条件变量唤醒 → 所有线程安全退出

**要理解的关键概念：**
- **条件变量 (condition_variable)** — `wait(lock, predicate)` 在队列空时阻塞，`notify_all()` 唤醒
- **为什么 `clear()` 后必须 `notify_all()`** — 不通知的话等待线程永远看不到队列状态变化
- **哨兵标记 (Sentinel)** — 用特殊指针值 (0x1) 在数据流中传递控制信号，避免改变数据结构
- **解码器排水 (Drain)** — `avcodec_send_packet(ctx, nullptr)` 触发 FFmpeg 将内部缓存的 B 帧/P 帧全部吐出
- **FSM 状态转换** — `PLAYING → EOF_PAUSED → (Seek)→ PLAYING` 或 `→ (Stop)→ EXIT`

**为什么渲染线程是唯一发令枪：**
- Demux/Decode 退出意味着"不再生产新数据"
- 但渲染线程才知道"最后一帧已上屏"
- 冲水帧到达渲染线程 = 整个管线的最后一滴血已被消费
- 此时才能安全地通知用户"播放完毕"

**代码对应：**
| 做什么 | 看哪个文件 | 关键行 |
|--------|-----------|--------|
| 哨兵标记定义 | `AVPacketQueue.h`, `AVFrameQueue.h` | `s_flushPktMarker`, `s_flushFrMarker` |
| Demux EOF 冲水+休眠 | `VodController.cpp` → `runDemux()` | `AVERROR_EOF` → `push(s_flushPktMarker)` → sleep |
| Decode 排水 | `VodController.cpp` → `runVideoDecode()` | `avcodec_send_packet(nullptr)` + `receive_frame` 循环 |
| Render 冲水帧处理 | `VodController.cpp` → `runVideoRender()` | `videoFrame == s_flushFrMarker` → `onPlaybackEOF` |
| EOF 暂停态 | `VodController.cpp` → `onPlaybackEOF()` | `m_isEOF=true; m_isPaused=true` |
| Seek 唤醒 | `VodController.cpp` → `seekRelative()` | `m_isEOF=false; m_isSeeking=true` |
| Stop 安全退出 | `VodController.cpp` → `stopPlayVod()` | `abort()` → 所有线程 `pop()` 返回 null → break |

---

## 三、给别人讲这个项目的 5 分钟模板

> "我做了一个 HDR 视频播放器。UI 用 Qt Quick QML，底层解码用 FFmpeg + GPU 硬解。
> 渲染部分用了策略模式：Windows MSVC 下走 D3D11 + DirectComposition，能输出真 HDR 画面；
> MinGW 下走 OpenGL SDR 做降级兼容。
> HDR 管线是我自己写的：BT.2020 YCbCr → PQ EOTF (ST.2084) → scRGB 线性浮点 → DWM 合成。
> 中间踩了五个大坑：D3D11 设备跨线程创建、ANGLE 跟自建设备 GPU 串行、
> HLSL float3x3 常量缓冲区 padding 对齐、子 HWND scRGB 黑屏、
> 播放结束卡死（冲水包排水管线+FSM状态机解决）。
> 渲染线程抢跑空指针崩溃。最终还是用 DirectComposition 的 Visual Tree 解决了。
> 这个项目我从零搭建了完整的 Windows HDR 渲染管线，能看 4K HDR 视频，
> 代码量大约 5000 行 C++/QML。"

---

## 四、推荐的学习路线（从哪开始读代码）

**如果你是新手，按这个顺序看：**

1. **main.cpp** — 理解程序入口，渲染器怎么注册到 QML
2. **IVideoRenderer.h** — 理解策略模式接口
3. **VideoRenderItem.cpp** — 看 OpenGL SDR 路径，理解 QQuickFBO
4. **VodPlayerView.qml** — 看 UI 怎么调用 VideoRenderer
5. **VodController.cpp** — 看 FFmpeg 解码管线 + 5 线程架构
6. **D3D11Renderer.cpp → initD3D11()** — 看 DComp 初始化
7. **D3D11Renderer.cpp → g_ps shader** — 看 HLSL PQ EOTF
8. **D3D11Renderer.cpp → render()** — 看每帧渲染管线
9. **CHANGELOG.md** — 看项目演进和踩坑记录

**如果你想面试讲这个项目，重点准备这几个点：**
- DComp 为什么替代子 HWND（技术选型逻辑）
- `std::atomic<bool>` acquire/release 为什么重要（并发编程基础）
- PQ EOTF 公式逐行解释（色彩科学基础）
- HLSL float3x3 padding 问题及 float4 解法的细节（GPU 编程功底）
