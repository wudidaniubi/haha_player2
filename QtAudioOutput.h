#pragma once

#include "IAudioOutput.h"
#include "DemuxTypes.h"
#include <array>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>

class QAudioSink;
class QTimer;
class AudioPlayDevice;

enum class AudioOutputState { Closed, Opened, Started, Paused, Stopped };

// ── Internal clock model ────────────────────────────────────
struct AudioClockEpoch {
    SessionId      sessionId{0};
    SeekGeneration generation{0};
    int64_t        processedBaseUs{0};
    int64_t        outputFrameBase{0};
    bool           valid{false};
};

struct AudioClockSegment {
    SessionId      sessionId{0};
    SeekGeneration generation{0};
    int64_t        outputFrameBegin{0};
    int64_t        mediaPtsBeginUs{0};
    int            speedPercent{100};
};

class QtAudioOutput final : public IAudioOutput {
public:
    QtAudioOutput();
    ~QtAudioOutput() override;

    bool open(const AudioFormat& format) override;
    void start(AudioFrameQueue* queue, double timeBase) override;
    void start(AudioFrameQueue* queue, double timeBase,
               SessionId outputSid,
               std::function<SeekGeneration()> generationProvider);

    void pause() override;
    void resume() override;
    void flushForSeek();
    void stop() override;
    void close();

    void setVolume(double volume) override;
    double getCurrentTime() override;
    void resetTime(double newTime) override;
    void setSpeed(double speed) override;

    AudioOutputState state() const { return m_state; }
    bool isOpen() const;
    int error() const;

    // Real playback clock (B2B-2B)
    AudioClockSnapshot playbackClock() const override;

private:
    // ── P3-A: State-aware clock diag dedup ──
    struct AudioClockDiagState {
        bool initialized = false;
        uint64_t sid = 0;
        uint64_t gen = 0;
        int64_t procUs = 0;
        int64_t outFrames = 0;
        int64_t mediaPtsUs = AV_NOPTS_VALUE;
        int64_t lastLogUs = 0;
        int speed = 100;
        int sampleRate = 0;
        bool valid = false;
        AudioOutputState state = AudioOutputState::Closed;
    };
    AudioClockDiagState m_clockDiag;

private:
    void onBoundary(const AudioClockBoundary& b);
    void publishClock();
    void resetClockEpoch();

    QAudioSink* m_audioSink = nullptr;
    AudioPlayDevice* m_audioDevice = nullptr;
    QTimer* m_clockTimer = nullptr;
    AudioOutputState m_state{AudioOutputState::Closed};
    double m_volume = 1.0;
    int m_sampleRate = 44100;

    // Clock epoch + segments
    mutable std::mutex m_clockMutex;
    AudioClockEpoch m_epoch;
    std::deque<AudioClockSegment> m_segments;
    AudioClockSnapshot m_publishedSnapshot;

    // SPSC boundary queue (audio callback → QTimer), no malloc, no blocking
    static constexpr size_t kBoundaryQueueSize = 32;
    std::array<AudioClockBoundary, kBoundaryQueueSize> m_boundaryQueue{};
    std::atomic<uint32_t> m_boundaryWrite{0};
    std::atomic<uint32_t> m_boundaryRead{0};
    std::atomic<bool> m_boundaryOverflowed{false};
    bool m_clockFaulted{false};

    void transition(AudioOutputState to, const char* context);
};
