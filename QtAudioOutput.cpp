#include "QtAudioOutput.h"
#include "AudioPlayDevice.h"
#include "AudioFrameQueue.h"
#include "Logger.h"
#include <chrono>
#include <QAudioSink>
#include <QAudioFormat>
#include <QMediaDevices>
#include <QThread>
#include <QTimer>

QtAudioOutput::QtAudioOutput() {}

QtAudioOutput::~QtAudioOutput() {
    close();
}

void QtAudioOutput::transition(AudioOutputState to, const char* context) {
    (void)context;
    m_state = to;
}

bool QtAudioOutput::open(const AudioFormat& format) {
    if (m_state != AudioOutputState::Closed) close();
    m_sampleRate = format.sampleRate;
    QAudioFormat qformat;
    qformat.setSampleRate(format.sampleRate);
    qformat.setChannelConfig(format.channelCount == 2 ? QAudioFormat::ChannelConfigStereo : QAudioFormat::ChannelConfigMono);
    qformat.setSampleFormat(format.sampleSize == 2 ? QAudioFormat::Int16 : QAudioFormat::Unknown);

    m_audioSink = new QAudioSink(qformat, nullptr);
    m_audioSink->setVolume(m_volume);
    transition(AudioOutputState::Opened, "open");
    Logger::info(LogCategory::Audio, "AUDIO_OUTPUT_OPEN_END state=Opened sampleRate=%d\n", m_sampleRate);
    return true;
}

void QtAudioOutput::start(AudioFrameQueue* queue, double timeBase) {
    start(queue, timeBase, 0, {}); }

void QtAudioOutput::start(AudioFrameQueue* queue, double timeBase,
                           SessionId outputSid,
                           std::function<SeekGeneration()> generationProvider) {
    if (!m_audioSink) return;
    if (m_state == AudioOutputState::Started || m_state == AudioOutputState::Paused) {
        flushForSeek();
    }

    resetClockEpoch();

    m_audioDevice = new AudioPlayDevice(outputSid, queue, timeBase,
        std::move(generationProvider),
        [this](const AudioClockBoundary& b) { onBoundary(b); },
        nullptr);

    int bytesPerFrame = m_audioSink->format().bytesPerFrame();
    int sampleRate = m_audioSink->format().sampleRate();
    if (bytesPerFrame <= 0 || sampleRate <= 0) {
        Logger::error(LogCategory::Audio, "AUDIO_OUTPUT_START_END invalidFormat bpf=%d sr=%d\n", bytesPerFrame, sampleRate);
        return;
    }
    m_audioDevice->setOutputFormat(bytesPerFrame, sampleRate);

    // 1.3 is empirical buffer compensation factor
    double latency = static_cast<double>(m_audioSink->bufferSize()) / 1.3 / bytesPerFrame / sampleRate;
    m_audioDevice->setBufferLatency(latency);
    m_audioSink->start(m_audioDevice);
    transition(AudioOutputState::Started, "start");

    // Clock publishing timer (~20ms) — must run on Qt owner thread
    Q_ASSERT(m_audioSink && QThread::currentThread() == m_audioSink->thread());
    if (!m_clockTimer) {
        m_clockTimer = new QTimer();
        m_clockTimer->setInterval(20);
        QObject::connect(m_clockTimer, &QTimer::timeout, m_clockTimer,
            [this]() { publishClock(); });
    }
    m_clockTimer->start();

    Logger::info(LogCategory::Audio,
        "AUDIO_OUTPUT_START_END state=Started err=%d\n",
        (int)m_audioSink->error());
}

void QtAudioOutput::pause() {
    if (m_state != AudioOutputState::Started && m_state != AudioOutputState::Paused) return;
    if (m_audioSink) m_audioSink->suspend();
    transition(AudioOutputState::Paused, "pause");
    Logger::info(LogCategory::Audio, "AUDIO_OUTPUT_PAUSE state=Paused\n");
}

void QtAudioOutput::resume() {
    if (m_state != AudioOutputState::Paused) return;
    if (m_audioSink) m_audioSink->resume();
    transition(AudioOutputState::Started, "resume");
    Logger::info(LogCategory::Audio, "AUDIO_OUTPUT_RESUME state=Started\n");
}

void QtAudioOutput::flushForSeek() {
    if (!m_audioSink) return;
    Logger::info(LogCategory::Audio, "AUDIO_OUTPUT_SEEK_FLUSH_BEGIN state=%d\n", (int)m_state);

    m_audioSink->stop();
    m_audioSink->reset();

    if (m_audioDevice) {
        m_audioDevice->deleteLater();
        m_audioDevice = nullptr;
    }
    resetClockEpoch();
    transition(AudioOutputState::Opened, "flushForSeek");
    Logger::info(LogCategory::Audio, "AUDIO_OUTPUT_SEEK_FLUSH_END state=Opened\n");
}

void QtAudioOutput::stop() {
    if (m_state == AudioOutputState::Closed ||
        m_state == AudioOutputState::Stopped) return;
    Logger::info(LogCategory::Audio, "AUDIO_OUTPUT_STOP_BEGIN state=%d\n", (int)m_state);

    if (m_audioSink) {
        m_audioSink->stop();
        m_audioSink->reset();
    }
    if (m_audioDevice) {
        m_audioDevice->resetFirstOutputDiagQuiescent();
        m_audioDevice->deleteLater();
        m_audioDevice = nullptr;
    }
    resetClockEpoch();
    transition(AudioOutputState::Stopped, "stop");
    Logger::info(LogCategory::Audio, "AUDIO_OUTPUT_STOP_END\n");
}

void QtAudioOutput::close() {
    if (m_state == AudioOutputState::Closed) return;
    Logger::info(LogCategory::Audio, "AUDIO_OUTPUT_CLOSE_BEGIN state=%d\n", (int)m_state);
    stop();

    if (m_clockTimer) {
        Q_ASSERT(QThread::currentThread() == m_clockTimer->thread());
        m_clockTimer->stop(); delete m_clockTimer; m_clockTimer = nullptr;
    }
    if (m_audioSink) { m_audioSink->deleteLater(); m_audioSink = nullptr; }
    transition(AudioOutputState::Closed, "close");
    Logger::info(LogCategory::Audio, "AUDIO_OUTPUT_CLOSE_END\n");
}

// ── Clock infrastructure ─────────────────────────────────────
void QtAudioOutput::resetClockEpoch() {
    // Caller must ensure audio producer (readData) has been stopped.
    std::lock_guard<std::mutex> lk(m_clockMutex);
    m_clockFaulted = false;
    m_epoch = {};
    m_segments.clear();
    m_publishedSnapshot = {};
    m_boundaryWrite.store(0, std::memory_order_relaxed);
    m_boundaryRead.store(0, std::memory_order_relaxed);
    m_boundaryOverflowed.store(false, std::memory_order_relaxed);
}

void QtAudioOutput::onBoundary(const AudioClockBoundary& b) {
    // Lock-free SPSC write from audio callback thread
    uint32_t w = m_boundaryWrite.load(std::memory_order_relaxed);
    uint32_t r = m_boundaryRead.load(std::memory_order_acquire);
    if (w - r >= kBoundaryQueueSize) {
        m_boundaryOverflowed.store(true, std::memory_order_release);
        return;
    }
    m_boundaryQueue[w % kBoundaryQueueSize] = b;
    m_boundaryWrite.store(w + 1, std::memory_order_release);
}

void QtAudioOutput::publishClock() {
    if (!m_audioSink || !m_audioDevice) return;

    std::lock_guard<std::mutex> lk(m_clockMutex);

    if (m_clockFaulted) {
        // Overflow occurred — drain boundary queue without rebuilding epoch
        uint32_t w = m_boundaryWrite.load(std::memory_order_acquire);
        m_boundaryRead.store(w, std::memory_order_relaxed);
        m_publishedSnapshot = {};
        return;
    }

    // Consume all pending boundaries from ring buffer
    while (true) {
        uint32_t w = m_boundaryWrite.load(std::memory_order_acquire);
        uint32_t r = m_boundaryRead.load(std::memory_order_relaxed);
        if (r == w) break;  // unsigned wrap-safe empty check

        // Copy before advancing read index (producer may reuse slot after release)
        const AudioClockBoundary b = m_boundaryQueue[r % kBoundaryQueueSize];
        m_boundaryRead.store(r + 1, std::memory_order_release);

        // Epoch change: session or generation differs
        const bool epochChanged =
            !m_epoch.valid ||
            b.sessionId != m_epoch.sessionId ||
            b.generation != m_epoch.generation;

        if (epochChanged) {
            bool isFirstEpoch = !m_epoch.valid;
            m_epoch.sessionId = b.sessionId;
            m_epoch.generation = b.generation;
            // Paired baseline: procUs at boundary time, frame base fixed at 0
            m_epoch.processedBaseUs = m_audioSink->processedUSecs();
            m_epoch.outputFrameBase = 0;
            m_epoch.valid = true;
            if (!isFirstEpoch) m_segments.clear();

            AudioClockSegment seg;
            seg.sessionId = b.sessionId;
            seg.generation = b.generation;
            seg.outputFrameBegin = b.outputFrameBegin;
            seg.mediaPtsBeginUs = b.mediaPtsBeginUs;
            seg.speedPercent = b.speedPercent;
            m_segments.push_back(seg);

            Logger::info(LogCategory::Audio,
                "AUDIO_CLOCK_EPOCH_START sid=%llu gen=%llu baseProcUs=%lld baseFrame=%lld speed=%d segFrame=%lld segPts=%lld",
                (unsigned long long)b.sessionId, (unsigned long long)b.generation,
                (long long)m_epoch.processedBaseUs, (long long)m_epoch.outputFrameBase, b.speedPercent,
                (long long)b.outputFrameBegin, (long long)b.mediaPtsBeginUs);
        } else {
            // New speed segment within same epoch
            AudioClockSegment seg;
            seg.sessionId = b.sessionId;
            seg.generation = b.generation;
            seg.outputFrameBegin = b.outputFrameBegin;
            seg.mediaPtsBeginUs = b.mediaPtsBeginUs;
            seg.speedPercent = b.speedPercent;
            m_segments.push_back(seg);

            Logger::info(LogCategory::Audio,
                "AUDIO_CLOCK_SPEED_SEGMENT sid=%llu gen=%llu frame=%lld pts=%lld speed=%d",
                (unsigned long long)b.sessionId, (unsigned long long)b.generation,
                (long long)b.outputFrameBegin, (long long)b.mediaPtsBeginUs, b.speedPercent);
        }
    }

    // Check overflow flag (set by producer when queue was full)
    bool overflowed = m_boundaryOverflowed.exchange(false, std::memory_order_acq_rel);
    if (overflowed) {
        Logger::warn(LogCategory::Audio, "AUDIO_CLOCK_BOUNDARY_OVERFLOW\n");
        m_clockFaulted = true;
        m_epoch = {};
        m_segments.clear();
        m_publishedSnapshot = {};
        return;
    }

    // Diag: consume audio first-output pending event (set by readData)
    if (m_audioDevice) {
        AudioPlayDevice::FirstOutputDiagEvent evt;
        while (m_audioDevice->tryPopFirstOutputDiagEvent(evt)) {
            Logger::info(LogCategory::Audio,
                "SEEK_AUDIO_FIRST_OUTPUT sid=%llu gen=%llu itemPtsUs=%lld actualOutputPtsUs=%lld bytes=%u frameOffset=%llu eventUs=%lld",
                (unsigned long long)evt.sid, (unsigned long long)evt.gen,
                (long long)evt.itemPtsUs, (long long)evt.actualOutputPtsUs,
                (unsigned int)evt.bytesCopied, (unsigned long long)evt.outputFrameOffset, (long long)evt.eventUs);
        }
        uint32_t dropped = m_audioDevice->takeFirstOutputDiagDropped();
        if (dropped > 0) Logger::warn(LogCategory::Audio,
            "SEEK_AUDIO_FIRST_OUTPUT_DIAG_DROPPED count=%u\n", (unsigned int)dropped);
    }

    // Publish snapshot
    if (!m_epoch.valid || m_segments.empty()) {
        m_publishedSnapshot = {};
        return;
    }

    qint64 procUs = m_audioSink->processedUSecs();
    int64_t outputFrames = m_epoch.outputFrameBase
        + (procUs - m_epoch.processedBaseUs) * m_sampleRate / 1'000'000;

    // Find the segment containing outputFrames (last segment where begin ≤ outputFrames)
    const AudioClockSegment* seg = &m_segments.front();
    for (auto it = m_segments.rbegin(); it != m_segments.rend(); ++it) {
        if (it->outputFrameBegin <= outputFrames) {
            seg = &(*it);
            break;
        }
    }

    int64_t frameOffset = outputFrames - seg->outputFrameBegin;
    if (frameOffset < 0) frameOffset = 0;
    int64_t mediaPtsUs = seg->mediaPtsBeginUs
        + frameOffset * 1'000'000LL * seg->speedPercent / 100 / m_sampleRate;

    m_publishedSnapshot.sessionId = seg->sessionId;
    m_publishedSnapshot.generation = seg->generation;
    m_publishedSnapshot.mediaPtsUs = mediaPtsUs;
    m_publishedSnapshot.speedPercent = seg->speedPercent;
    m_publishedSnapshot.valid = true;

    // ── P3-A: State-aware clock sample dedup ──
    // Playing: 5s interval. Paused: one freeze snapshot then silent.
    // State/id/config change: immediate log. Stop/Closed: silent.
    if (m_state == AudioOutputState::Started || m_state == AudioOutputState::Paused) {
        const int64_t nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const bool firstLog = !m_clockDiag.initialized;
        const bool identityChanged =
            seg->sessionId != m_clockDiag.sid ||
            seg->generation != m_clockDiag.gen;
        const bool stateChanged = m_state != m_clockDiag.state;
        const bool configChanged =
            m_publishedSnapshot.valid != m_clockDiag.valid ||
            seg->speedPercent != m_clockDiag.speed ||
            m_sampleRate != m_clockDiag.sampleRate;
        const bool clockChanged =
            procUs != m_clockDiag.procUs ||
            outputFrames != m_clockDiag.outFrames ||
            mediaPtsUs != m_clockDiag.mediaPtsUs;
        const bool periodicDue = nowUs - m_clockDiag.lastLogUs >= 5'000'000;
        const bool periodicPlayingSample =
            m_state == AudioOutputState::Started &&
            clockChanged &&
            periodicDue;
        const bool shouldLog =
            firstLog ||
            identityChanged ||
            stateChanged ||
            configChanged ||
            periodicPlayingSample;
        if (shouldLog) {
            Logger::info(LogCategory::Audio,
                "AUDIO_CLOCK_SAMPLE sid=%llu gen=%llu state=%s valid=%d "
                "procUs=%lld outFrames=%lld mediaPtsUs=%lld speed=%d sr=%d",
                (unsigned long long)seg->sessionId, (unsigned long long)seg->generation,
                m_state == AudioOutputState::Started ? "Playing" :
                m_state == AudioOutputState::Paused  ? "Paused"  :
                m_state == AudioOutputState::Opened  ? "Opened"  : "Closed",
                m_publishedSnapshot.valid ? 1 : 0,
                (long long)procUs, (long long)outputFrames, (long long)mediaPtsUs,
                seg->speedPercent, m_sampleRate);
            m_clockDiag.initialized = true;
            m_clockDiag.sid = seg->sessionId;
            m_clockDiag.gen = seg->generation;
            m_clockDiag.state = m_state;
            m_clockDiag.valid = m_publishedSnapshot.valid;
            m_clockDiag.procUs = procUs;
            m_clockDiag.outFrames = outputFrames;
            m_clockDiag.mediaPtsUs = mediaPtsUs;
            m_clockDiag.speed = seg->speedPercent;
            m_clockDiag.sampleRate = m_sampleRate;
            m_clockDiag.lastLogUs = nowUs;
        }
    } else {
        m_clockDiag.initialized = false;
    }
}

AudioClockSnapshot QtAudioOutput::playbackClock() const {
    std::lock_guard<std::mutex> lk(m_clockMutex);
    return m_publishedSnapshot;
}

// ── Legacy clock (delegates to playback clock) ───────────────
double QtAudioOutput::getCurrentTime() {
    auto clock = playbackClock();
    if (clock.valid) return clock.mediaPtsUs / 1'000'000.0;
    return m_audioDevice ? m_audioDevice->getCurrentAudioTime() : 0.0;
}

// ── Other passthrough ────────────────────────────────────────
void QtAudioOutput::setVolume(double volume) {
    m_volume = volume;
    if (m_audioSink) m_audioSink->setVolume(volume);
}

void QtAudioOutput::resetTime(double newTime) {
    if (m_audioDevice) m_audioDevice->resetAudioTime(newTime);
}

void QtAudioOutput::setSpeed(double speed) {
    if (m_audioDevice) m_audioDevice->setSpeed(speed);
}

bool QtAudioOutput::isOpen() const {
    return m_audioDevice ? m_audioDevice->isOpen() : false;
}

int QtAudioOutput::error() const {
    return m_audioSink ? (int)m_audioSink->error() : 0;
}
