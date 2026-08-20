#pragma once

#include <QIODevice>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>
#include <atomic>

#include "DemuxTypes.h"
#include "IAudioOutput.h"

class AudioFrameQueue;

class AudioPlayDevice : public QIODevice
{
    Q_OBJECT
public:
    explicit AudioPlayDevice(SessionId outputSessionId,
                             AudioFrameQueue* queue, double timeBase,
                             std::function<SeekGeneration()> generationProvider,
                             std::function<void(const AudioClockBoundary&)> boundaryCallback,
                             QObject *parent = nullptr);
    ~AudioPlayDevice();

    double getCurrentAudioTime();
    void resetAudioTime(double newTime);
    void setSpeed(double spd);
    void setBufferLatency(double sec) { m_bufferLatency = sec; }
    bool setOutputFormat(int bytesPerFrame, int sampleRate);

    int64_t totalOutputFrames() const {
        auto bytes = m_totalOutputBytes.load(std::memory_order_relaxed);
        return m_bytesPerFrame > 0 ? bytes / m_bytesPerFrame : 0;
    }
    void resetForEpoch() {
        m_currentPcmItem.reset();
        m_totalOutputBytes.store(0, std::memory_order_relaxed);
        m_lastBoundarySpeed = -1; m_lastBoundaryGen = 0;
        m_lastBoundarySid = 0;
    }

    // Diag: first-output SPSC event ring
    struct FirstOutputDiagEvent {
        uint64_t sid{0}; uint64_t gen{0};
        int64_t itemPtsUs{0}; int64_t actualOutputPtsUs{0}; int64_t eventUs{0};
        uint32_t bytesCopied{0}; uint64_t outputFrameOffset{0};
    };
    bool tryPopFirstOutputDiagEvent(FirstOutputDiagEvent& out) noexcept;
    uint32_t takeFirstOutputDiagDropped() noexcept;
    void resetFirstOutputDiagQuiescent() noexcept;

protected:
    bool isSequential() const override;
    bool atEnd() const override;
    qint64 bytesAvailable() const override;
    qint64 readData(char *data, qint64 maxlen) override;
    qint64 writeData(const char *data, qint64 len) override;

private:
    AudioFrameQueue* m_queue;
    double m_timeBase;
    SessionId m_outputSessionId;
    std::function<SeekGeneration()> m_generationProvider;
    std::function<void(const AudioClockBoundary&)> m_boundaryCallback;

    std::optional<AudioPcmItem> m_currentPcmItem;

    double m_currentAudioTime{0.0};
    double m_speed{1.0};
    double m_bufferLatency{0.12};
    mutable std::mutex m_timeMutex;

    void advanceOutputBytesLocked(qint64 bytes);

    std::atomic<int64_t> m_totalOutputBytes{0};
    int     m_lastBoundarySpeed{-1};
    uint64_t m_lastBoundaryGen{0};
    uint64_t m_lastBoundarySid{0};
    int     m_bytesPerFrame{0};
    int     m_sampleRate{0};

    // Diag: first-output SPSC ring (producer: readData thread)
    static constexpr size_t kDiagQueueSize = 16;
    std::array<FirstOutputDiagEvent, kDiagQueueSize> m_diagQueue{};
    std::atomic<uint32_t> m_diagWrite{0};
    std::atomic<uint32_t> m_diagRead{0};
    std::atomic<uint32_t> m_diagDropped{0};
    // Producer-only latch (no cross-thread access needed after quiescent reset)
    uint64_t m_diagLastSid{0};
    uint64_t m_diagLastGen{0};
    bool     m_diagHasLastKey{false};

    bool m_inUnderrun{false};
    uint64_t m_underrunCount{0};
    int64_t m_lastUnderrunLogUs{0};
};
