#pragma once

#include <cstdint>

struct AudioFormat {
    int sampleRate;
    int channelCount;
    int sampleSize;
};

// ── Audio playback clock ────────────────────────────────────
struct AudioClockSnapshot {
    bool           valid{false};
    uint64_t       sessionId{0};
    uint64_t       generation{0};
    int64_t        mediaPtsUs{0};
    int            speedPercent{100};
};

struct AudioClockBoundary {
    uint64_t       sessionId{0};
    uint64_t       generation{0};
    int64_t        outputFrameBegin{0};
    int64_t        mediaPtsBeginUs{0};
    int            speedPercent{100};
};

class AudioFrameQueue;

class IAudioOutput {
public:
    virtual ~IAudioOutput() = default;

    virtual bool open(const AudioFormat& format) = 0;
    virtual void start(AudioFrameQueue* queue, double timeBase) = 0;
    virtual void pause() = 0;
    virtual void resume() = 0;
    virtual void stop() = 0;
    virtual void setVolume(double volume) = 0;

    virtual double getCurrentTime() = 0;
    virtual void resetTime(double newTime) = 0;
    virtual void setSpeed(double speed) = 0;

    // New: real playback clock
    virtual AudioClockSnapshot playbackClock() const = 0;
};
