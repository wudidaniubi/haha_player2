#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <queue>

#include "DemuxTypes.h"

class AVPacketQueue {
public:
    AVPacketQueue() {}

    ~AVPacketQueue() { clear(); }

    void push(PacketItem&& item) {
        static_cast<void>(pushAndGetByteSize(std::move(item)));
    }

    // Same as push(), but returns the byte size AFTER enqueue (observed within lock).
    // Allows TrackBuffer to update peakBytes without a second lock acquisition.
    int pushAndGetByteSize(PacketItem&& item) {
        int itemSize = (item.kind == PacketItemKind::Data && item.packet) ? item.packet->size : 0;
        int bytesAfter = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_queue.push(std::move(item));
            m_totalByteSize.fetch_add(itemSize, std::memory_order_relaxed);
            bytesAfter = m_totalByteSize.load(std::memory_order_relaxed);
        }
        m_cond.notify_one();
        return bytesAfter;
    }

    QueuePopResult pop(PacketItem& outItem) {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cond.wait(lock, [this] {
            return m_aborted ||
                   m_seekRequested ||
                   m_controlWakeEpoch != m_controlConsumedEpoch ||
                   !m_queue.empty() ||
                   (m_eof && !m_eofReported);
        });

        // Priority: Aborted > SeekRequested > ControlChanged > Data > EndOfStream
        if (m_aborted)
            return QueuePopResult::Aborted;

        if (m_seekRequested) {
            // Broadcast flag — not consumed here; cleared by Seek transaction reset()
            return QueuePopResult::SeekRequested;
        }

        if (m_controlWakeEpoch != m_controlConsumedEpoch) {
            m_controlConsumedEpoch = m_controlWakeEpoch;
            return QueuePopResult::ControlChanged;
        }

        if (!m_queue.empty()) {
            outItem = std::move(m_queue.front());
            m_queue.pop();
            if (outItem.kind == PacketItemKind::Data && outItem.packet) {
                m_totalByteSize.fetch_sub(outItem.packet->size, std::memory_order_relaxed);
                m_condNotFull.notify_one();
            }
            return QueuePopResult::Data;
        }

        if (m_eof && !m_eofReported) {
            m_eofReported = true;
            return QueuePopResult::EndOfStream;
        }

        return QueuePopResult::Aborted;
    }

    void abort() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_aborted = true;
        }
        m_cond.notify_all();
        m_condNotFull.notify_all();
    }

    void reset() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_aborted = false;
            m_seekRequested = false;
            m_controlWakeEpoch = 0;
            m_controlConsumedEpoch = 0;
            m_eof = false;
            m_eofReported = false;
        }
        m_cond.notify_all();
    }

    void signalSeekRequested() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_seekRequested = true;
        }
        m_cond.notify_all();
        m_condNotFull.notify_all();
    }

    void signalControlChanged() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_controlWakeEpoch;
        }
        m_cond.notify_all();
    }

    // P0-1B-1A: Control-only wait — wakes on Abort/Seek/ControlChanged only.
    // Intentionally ignores Data. Consumes ControlChanged epoch.
    enum class ControlWaitResult { ControlChanged, SeekRequested, Aborted };

    ControlWaitResult waitControlOrInterrupt() {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cond.wait(lock, [this] {
            return m_aborted ||
                   m_seekRequested ||
                   m_controlWakeEpoch != m_controlConsumedEpoch;
        });
        if (m_aborted)
            return ControlWaitResult::Aborted;
        if (m_seekRequested)
            return ControlWaitResult::SeekRequested;
        // ControlChanged — consume epoch
        m_controlConsumedEpoch = m_controlWakeEpoch;
        return ControlWaitResult::ControlChanged;
    }

    void signalEndOfStream() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_eof = true;
            m_eofReported = false;
        }
        m_cond.notify_all();
    }

    bool isEOF() const { return m_eof; }

    int size() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return (int)m_queue.size();
    }

    int getByteSize() const {
        return m_totalByteSize.load(std::memory_order_relaxed);
    }

    QueueWaitResult waitUntilBelow(int maxBytes) {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_condNotFull.wait(lock, [this, maxBytes] {
            return m_aborted || m_seekRequested || m_totalByteSize.load(std::memory_order_relaxed) < maxBytes;
        });
        if (m_aborted) return QueueWaitResult::Aborted;
        if (m_seekRequested) return QueueWaitResult::SeekRequested;
        return QueueWaitResult::Ready;
    }

    void clear() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            while (!m_queue.empty()) {
                m_queue.pop();  // PacketItem destructor frees AVPacket
            }
            m_totalByteSize.store(0, std::memory_order_relaxed);
        }
        m_cond.notify_all();
        m_condNotFull.notify_all();
    }

private:
    std::queue<PacketItem> m_queue;
    mutable std::mutex m_mutex;
    std::condition_variable m_cond;
    std::condition_variable m_condNotFull;
    bool             m_aborted{false};
    bool             m_seekRequested{false};
    uint64_t         m_controlWakeEpoch{0};
    uint64_t         m_controlConsumedEpoch{0};
    bool             m_eof{false};
    bool             m_eofReported{false};
    std::atomic<int> m_totalByteSize{0};
};
