#pragma once
#include "LiveConfig.h"
#include "LiveTypes.h"
#include "SceneRuntime.h"
#include <string>
#include <mutex>

class IVideoRenderer;

extern "C" {
#include <libswscale/swscale.h>
#include <libavutil/frame.h>
}

class VideoEncoderH264;
class LivePusher;

class LiveSession {
public:
    explicit LiveSession(const LiveConfig& cfg);
    ~LiveSession();

    bool start();
    void run();
    void stop();

    void requestStop();
    bool isRunning() const { return m_state == LiveState::Running; }
    LiveConfig  getConfig()     const { return m_cfg; }
    LiveState   getState()      const { return m_state; }
    std::string getLastError()  const { return m_lastError; }
    LiveStats   getStats()      const { return m_stats; }

    bool setPipEnabled(bool enabled);
    bool setMicEnabled(bool enabled);
    bool updatePipRect(int x, int y, int w, int h);

    // 运行中动态静音/静画（不重建线程）
    void setPipMuted(bool muted) { m_pipMuted = muted; }
    void setMicMuted(bool muted) { m_micMuted = muted; }
    void setPreviewRenderer(IVideoRenderer* r) { m_previewRenderer = r; }

    // 音频处理
    void setMicGain(float g)   { m_micGain = g; }
    void setNoiseGate(float g) { m_noiseGate = g; }
    float audioPeak() const    { return m_audioPeak; }
    float audioRms() const     { return m_audioRms; }

    // 运行中动态修改 PIP rect
    void setRuntimePipRect(int x, int y, int w, int h);

private:
    struct PipRect { int x=0, y=0, w=320, h=180; };
    PipRect getRuntimePipRect();
    bool initDesktop();
    bool initCamera();
    bool initAudio();
    bool initEncoder();
    bool initPusher();

    void setError(const char* msg);
    void cameraLoop();
    void audioLoop();
    void mainLoop();
    void printStats();

    LiveConfig  m_cfg;
    SceneConfig m_scene;
    SceneRuntime m_rt;
    LiveState   m_state = LiveState::Idle;
    std::string m_lastError;
    LiveStats   m_stats;
    bool m_stopped = false;

    std::atomic<bool> m_pipMuted{false};
    std::atomic<bool> m_micMuted{false};
    std::atomic<IVideoRenderer*> m_previewRenderer{nullptr};

    std::atomic<float> m_micGain{1.0f};
    std::atomic<float> m_noiseGate{0.001f};
    std::atomic<float> m_audioPeak{0.0f};
    std::atomic<float> m_audioRms{0.0f};

    std::mutex m_pipMutex;
    PipRect    m_pipRuntime;

    // 编码器 + 推流（非 source 归属）
    VideoEncoderH264* m_venc = nullptr;
    LivePusher*       m_pusher = nullptr;
};
