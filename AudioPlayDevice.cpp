#include "AudioPlayDevice.h"
#include "AudioFrameQueue.h"
#include "Logger.h"
#include <chrono>
#include <QDebug>

AudioPlayDevice::AudioPlayDevice(SessionId outputSessionId,
                                 AudioFrameQueue* queue, double timeBase,
                                 std::function<SeekGeneration()> generationProvider,
                                 std::function<void(const AudioClockBoundary&)> boundaryCallback,
                                 QObject *parent)
    : QIODevice(parent), m_queue(queue), m_timeBase(timeBase),
      m_outputSessionId(outputSessionId),
      m_generationProvider(std::move(generationProvider)),
      m_boundaryCallback(std::move(boundaryCallback))
{
    open(QIODevice::ReadOnly);
}

bool AudioPlayDevice::setOutputFormat(int bytesPerFrame, int sampleRate) {
    if (bytesPerFrame <= 0 || sampleRate <= 0) return false;
    m_bytesPerFrame = bytesPerFrame;
    m_sampleRate = sampleRate;
    return true;
}

void AudioPlayDevice::advanceOutputBytesLocked(qint64 bytes) {
    if (bytes <= 0 || m_bytesPerFrame <= 0 || m_sampleRate <= 0) return;
    m_totalOutputBytes.fetch_add(bytes, std::memory_order_relaxed);
    m_currentAudioTime += (static_cast<double>(bytes) / m_bytesPerFrame / m_sampleRate) * m_speed;
}

AudioPlayDevice::~AudioPlayDevice()
{
    m_currentPcmItem.reset();
}

double AudioPlayDevice::getCurrentAudioTime()
{
    std::lock_guard<std::mutex> lock(m_timeMutex);
    double t = m_currentAudioTime - m_bufferLatency;
    return t > 0 ? t : 0;
}

void AudioPlayDevice::resetAudioTime(double newTime)
{
    std::lock_guard<std::mutex> lock(m_timeMutex);
    m_currentAudioTime = newTime;
    m_currentPcmItem.reset();
}

void AudioPlayDevice::setSpeed(double spd)
{
    std::lock_guard<std::mutex> lock(m_timeMutex);
    m_speed = spd;
}

bool AudioPlayDevice::isSequential() const { return true; }

bool AudioPlayDevice::atEnd() const
{
    if (!m_queue) return true;
    std::lock_guard<std::mutex> lock(m_timeMutex);
    return m_queue->getByteSize() == 0 && !m_currentPcmItem.has_value();
}

qint64 AudioPlayDevice::bytesAvailable() const
{
    if (!m_queue) return 0;
    std::lock_guard<std::mutex> lock(m_timeMutex);
    qint64 leftover = m_currentPcmItem ? static_cast<qint64>(m_currentPcmItem->size - m_currentPcmItem->readOffset) : 0;
    return m_queue->getByteSize() + leftover + QIODevice::bytesAvailable();
}

qint64 AudioPlayDevice::readData(char *data, qint64 maxlen)
{
    if (!m_queue) return 0;
    qint64 totalRead = 0;
    const SeekGeneration currentGen = m_generationProvider();

    // 1. Leftover from previous partial read (under lock to close race with resetAudioTime)
    {
        std::lock_guard<std::mutex> lock(m_timeMutex);
        if (m_currentPcmItem.has_value()) {
            auto& item = *m_currentPcmItem;
            if (item.sessionId != m_outputSessionId || item.generation != currentGen) {
                m_currentPcmItem.reset();
                // fall through to new-items loop
            } else {
                qint64 remaining = static_cast<qint64>(item.size - item.readOffset);
                qint64 copySize = qMin(maxlen, remaining);
                memcpy(data, item.data.get() + item.readOffset, copySize);
                totalRead += copySize;
                advanceOutputBytesLocked(copySize);
                item.readOffset += static_cast<std::size_t>(copySize);
                if (item.readOffset >= item.size) {
                    m_currentPcmItem.reset();
                }
            }
        }
    }
    // Lock released — fall through to Phase 2 naturally.
    // If leftover satisfied maxlen, the while loop below is skipped.

    // 2. New items
    while (totalRead < maxlen) {
        AudioPcmItem item;
        if (!m_queue->tryPop(item)) break;

        if (item.sessionId != m_outputSessionId || item.generation != currentGen) {
            static uint64_t stalePcmGen = 0; static int stalePcmCount = 0;
            if (item.generation != stalePcmGen) {
                if (stalePcmCount > 0) Logger::info(LogCategory::Audio,
                    "AUDIO_PCM_STALE_DROP_SUMMARY gen=%llu count=%d",
                    (unsigned long long)stalePcmGen, stalePcmCount);
                stalePcmGen = item.generation; stalePcmCount = 0;
            }
            if (++stalePcmCount == 1) Logger::info(LogCategory::Audio,
                "AUDIO_PCM_STALE_DROP itemGen=%llu curGen=%llu",
                (unsigned long long)item.generation, (unsigned long long)currentGen);
            continue;
        }

        // Unified boundary check before any copy
        if (m_boundaryCallback) {
            bool isNewEpoch = (item.sessionId != m_lastBoundarySid || item.generation != m_lastBoundaryGen);
            bool isSpeedChange = (m_lastBoundarySpeed >= 0 && item.speedPercent != m_lastBoundarySpeed);
            if (isNewEpoch || isSpeedChange) {
                if (isNewEpoch) m_totalOutputBytes.store(0, std::memory_order_relaxed);
                AudioClockBoundary b;
                b.sessionId = item.sessionId;
                b.generation = item.generation;
                b.outputFrameBegin = totalOutputFrames();
                b.mediaPtsBeginUs = (item.ptsUs != AV_NOPTS_VALUE) ? item.ptsUs : 0;
                b.speedPercent = item.speedPercent;
                m_boundaryCallback(b);
                m_lastBoundarySid = item.sessionId;
                m_lastBoundaryGen = item.generation;
                m_lastBoundarySpeed = item.speedPercent;
            }
        }

        {
            std::lock_guard<std::mutex> lock(m_timeMutex);
            qint64 bytesNeeded = maxlen - totalRead;
            if (static_cast<qint64>(item.size) <= bytesNeeded) {
                memcpy(data + totalRead, item.data.get(), item.size);
                totalRead += static_cast<qint64>(item.size);
                advanceOutputBytesLocked(static_cast<qint64>(item.size));
                // Diag: SPSC first-output event
                {
                    const bool isNewKey = !m_diagHasLastKey || item.sessionId != m_diagLastSid || item.generation != m_diagLastGen;
                    if (isNewKey && item.size > 0) {
                        uint32_t w = m_diagWrite.load(std::memory_order_relaxed);
                        uint32_t r = m_diagRead.load(std::memory_order_acquire);
                        if (w - r < kDiagQueueSize) {
                            m_diagQueue[w % kDiagQueueSize] = {
                                item.sessionId, item.generation,
                                (item.ptsUs != AV_NOPTS_VALUE) ? item.ptsUs : 0,
                                (item.ptsUs != AV_NOPTS_VALUE) ? item.ptsUs : 0,
                                std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch()).count(),
                                (uint32_t)item.size, 0
                            };
                            m_diagWrite.store(w + 1, std::memory_order_release);
                            m_diagHasLastKey = true;
                            m_diagLastSid = item.sessionId;
                            m_diagLastGen = item.generation;
                        } else {
                            m_diagDropped.fetch_add(1, std::memory_order_relaxed);
                            m_diagHasLastKey = true;
                            m_diagLastSid = item.sessionId;
                            m_diagLastGen = item.generation;
                        }
                    }
                }
            } else {
                memcpy(data + totalRead, item.data.get(), bytesNeeded);
                totalRead += bytesNeeded;
                advanceOutputBytesLocked(bytesNeeded);
                item.readOffset = static_cast<std::size_t>(bytesNeeded);
                m_currentPcmItem.emplace(std::move(item));
            }
        }
    }

    // Rate-limited underrun logging
    auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (totalRead == 0 && maxlen > 0) {
        if (!m_inUnderrun) {
            m_inUnderrun = true;
            m_underrunCount = 1;
            m_lastUnderrunLogUs = nowUs;
            Logger::warn(LogCategory::Audio, "AUDIO_UNDERRUN: started, queueBytes=%d\n",
                m_queue->getByteSize());
        } else {
            m_underrunCount++;
            if (m_lastUnderrunLogUs == 0 || nowUs - m_lastUnderrunLogUs > 5000000) {
                m_lastUnderrunLogUs = nowUs;
                Logger::warn(LogCategory::Audio, "AUDIO_UNDERRUN: ongoing count=%llu\n",
                    (unsigned long long)m_underrunCount);
            }
        }
    } else if (totalRead > 0 && m_inUnderrun) {
        m_inUnderrun = false;
        Logger::warn(LogCategory::Audio, "AUDIO_UNDERRUN: recovered, count=%llu durationMs=%.0f\n",
            (unsigned long long)m_underrunCount,
            m_underrunCount > 0 ? (nowUs - m_lastUnderrunLogUs) / 1000.0 : 0.0);
    }

    return totalRead;
}

qint64 AudioPlayDevice::writeData(const char *data, qint64 len)
{
    Q_UNUSED(data); Q_UNUSED(len);
    return 0;
}

bool AudioPlayDevice::tryPopFirstOutputDiagEvent(FirstOutputDiagEvent& out) noexcept {
    uint32_t r = m_diagRead.load(std::memory_order_relaxed);
    uint32_t w = m_diagWrite.load(std::memory_order_acquire);
    if (r == w) return false;
    out = m_diagQueue[r % kDiagQueueSize];
    m_diagRead.store(r + 1, std::memory_order_release);
    return true;
}

uint32_t AudioPlayDevice::takeFirstOutputDiagDropped() noexcept {
    return m_diagDropped.exchange(0, std::memory_order_acq_rel);
}

void AudioPlayDevice::resetFirstOutputDiagQuiescent() noexcept {
    m_diagRead.store(0, std::memory_order_relaxed);
    m_diagWrite.store(0, std::memory_order_relaxed);
    m_diagDropped.store(0, std::memory_order_relaxed);
    m_diagHasLastKey = false;
    m_diagLastSid = 0;
    m_diagLastGen = 0;
}
