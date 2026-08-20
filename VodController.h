#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QQuickItem>
#include <memory>
#include <atomic>
#include <mutex>
#include "AudioManager.h"
#include <QLoggingCategory>

#ifdef HAHA_ENABLE_D3D11_NATIVE
struct D3D11DeviceOwner;
struct D3D11SharedDeviceStatus {
    bool ownerReady{false};
    bool rendererBound{false};
    bool rendererInitialized{false};
    bool ffmpegSharedReady{false};
    bool sameDevice{false};
    bool multithreadProtected{false};
};
#endif

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#include <libavutil/time.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
}

#include "AVPacketQueue.h"
#include "IVideoRenderer.h"
#include "VodApiClient.h"
#include "PlayerOpenTypes.h"
#include "DemuxTypes.h"
#include <SoundTouch.h>

class QQuickItem;
class PlayerCore;
class QtAudioOutput;

Q_DECLARE_LOGGING_CATEGORY(lcVod)

class VodController : public QObject
{
    Q_OBJECT

public:
    explicit VodController(QObject *parent = nullptr);
    ~VodController();

    Q_INVOKABLE void setRenderItem(QQuickItem* item);
    Q_INVOKABLE void clearVideoRenderer() { m_renderItem = nullptr; m_pendingRenderItem = nullptr; }

    Q_INVOKABLE void fetchVideoUrl(const QString& videoId) { m_apiClient->fetchVideoList(videoId); }
    Q_INVOKABLE void fetchCategories()            { m_apiClient->fetchCategories(); }
    Q_INVOKABLE void startPlayVod(const QString& url);
    Q_INVOKABLE void stopPlayVod();

    // 🌟 新增：极速挂起接口，专供页面退出时调用
    Q_INVOKABLE void suspendPlay();

    Q_INVOKABLE void seekRelative(int seconds);
    Q_INVOKABLE void seekRelativeTagged(int seconds, const QString& source);
    Q_INVOKABLE void seekToTagged(int targetSeconds, const QString& source);
    Q_INVOKABLE void diagSeekGestureBegin(const QString& source);
    Q_INVOKABLE void diagSeekGestureEnd(const QString& source);
    Q_INVOKABLE void setVolume(double volume);
    Q_INVOKABLE void setSpeed(double speed);
    Q_INVOKABLE double speed() const { return m_speedPercent.load(std::memory_order_relaxed) / 100.0; }
    Q_INVOKABLE void togglePause();
    Q_INVOKABLE void switchAudioTrack(int index);

    void handleOpenResult(OpenResult result);

signals:
    void videoListReady(const QVariantList& videoList);
    void fetchFailed(const QString& errorMsg);
    void durationReady(int totalSeconds);
    void positionChanged(int currentSecond);
    void pausedStateChanged(bool isPaused);
    void categoriesReady(const QStringList& categories);
    void audioTracksReady(const QStringList& tracks);

private slots:
    bool finishStartPlayVod();
    void onPlaybackEOF(uint64_t eofSid);

private:
    // Open → handled via PlayerCore::onOpenResult callback

private:
    // Queue ownership → PlayerCore; borrowing refs via m_core->videoFrameQueue() / m_core->audioPcmQueue()
    // m_videoPacketQueue / m_audioPacketQueue → PlayerCore

    // m_isPlaying/m_isPaused/m_isEOF → PlayerCore
    // m_isOpening / m_isStopping / m_sessionId / m_openGeneration → PlayerCore
    // Open abort → PlayerCore; playback abort stays
    std::atomic<bool> m_playbackAbortRequested{false};
    std::atomic<bool> m_audioClipping{false};  // A-Decode 裁剪标志
    std::atomic<int>  m_seekTargetSeconds{0};
    std::atomic<int>  m_diagSeekRequestSeq{0};  // diagnostic: incremented per seekRelative()

    // Seek diagnostic: interaction tracking
    uint64_t m_diagInteractionSeq{0};
    uint64_t m_diagCurrentInteractionId{0};
    int      m_diagGestureCallCount{0};
    bool     m_diagGestureActive{false};
    std::atomic<double> m_clipTargetSeconds{0.0};  // fixed clipping target per seek cycle

    // AV sync tracking (per seek cycle)
    uint64_t m_lastSyncLoggedEpoch = 0;
    int m_syncStableCount = 0;
    bool m_syncStableReported = true;
    double m_syncInitialDiff = 0, m_syncMaxAbsDiff = 0;
    int m_syncFrames = 0;
    int m_lastReportedSecond = -1;

    std::mutex m_videoDecodeMutex;
    std::mutex m_audioDecodeMutex;

    void runVideoDecode();
    void runAudioDecode();
    void runVideoRender(uint64_t threadSid);
    void cleanupPreparedResources();
    void requestAbortAndJoinWorkers(uint64_t stoppedSid);
    void submitSeekToSeconds(int targetSeconds, const QString& source);

    DemuxSeekOutcome processPendingSeekForDemux(uint64_t sid, AVFormatContext* fmtCtx);

    AVFormatContext* m_borrowedFormatCtx = nullptr;  // non-owning, owned by PlayerCore
    AVCodecContext* m_videoCodecCtx = nullptr;
    AVCodecContext* m_audioCodecCtx = nullptr;
    SwrContext* m_swrCtx = nullptr;
    bool m_isHdr = false;
    bool m_isAV1 = false;
    bool m_useD3D11VA = false;
    enum class ZeroCopyState : uint8_t {
        Disabled,   // VOD_D3D11_ZERO_COPY not set
        Probing,    // waiting for first D3D11 frame to probe capability
        Enabled,    // native path confirmed, all frames go zero-copy
        Failed      // probe failed, all frames fall back to CPU
    };
    std::atomic<ZeroCopyState> m_zeroCopyState{ZeroCopyState::Disabled};

    int m_videoStreamIdx = -1;
    int m_audioStreamIdx = -1;
    AudioManager* m_audioManager = nullptr;
    double m_videoTimeBase = 0.0;
    double m_audioTimeBase = 0.0;

    AVChannelLayout m_outChannelLayout;
    AVSampleFormat m_outSampleFmt = AV_SAMPLE_FMT_S16;
    int m_outSampleRate = 44100;
    double m_volume = 1.0;

    VodApiClient* m_apiClient = nullptr;
    IVideoRenderer* m_renderItem = nullptr;
    QQuickItem* m_pendingRenderItem = nullptr;

    QtAudioOutput* m_audioOutput = nullptr;

#ifdef HAHA_ENABLE_D3D11_NATIVE
    std::shared_ptr<D3D11DeviceOwner> m_d3d11DeviceOwner;
    D3D11SharedDeviceStatus m_d3d11SharedStatus;
    bool m_rendererReadyRetryPending{false};
    int64_t m_rendererWaitStartedUs{0};
    int     m_rendererWaitAttempts{0};
    static constexpr int64_t kRendererWaitTimeoutUs = 30'000'000;  // 30s
    std::shared_ptr<D3D11DeviceOwner> ensureD3D11DeviceOwner();
    void refreshD3D11SharedDeviceStatus();
    void resetD3D11SharedSessionState();
    bool isD3D11SharedRendererReady() const;
    bool tryPrepareD3D11Renderer();
    void waitForRendererAndStart(uint64_t sid);
    void startPlaybackThreadsOnce(uint64_t sid);
#endif
    bool m_playbackThreadsStarted{false};
    SessionId m_threadsStartedSid{0};

    // Player threads — owned, joinable
    std::thread m_videoDecodeThread;
    std::thread m_audioDecodeThread;
    std::thread m_videoRenderThread;
    std::thread m_audioTrackSwitchThread;
    std::atomic<bool> m_audioTrackSwitching{false};

    // 倍速
    std::unique_ptr<soundtouch::SoundTouch> m_soundTouch;
    std::mutex m_soundTouchMutex;
    std::atomic<int> m_speedPercent{100}; // 100=1x, 200=2x



    // Phase 17A-2: pure C++ core
    std::unique_ptr<PlayerCore> m_core;
};
