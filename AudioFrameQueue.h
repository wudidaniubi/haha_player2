#pragma once
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <list>
#include <cstddef>
#include <cstdint>

#include "DemuxTypes.h"

class AudioFrameQueue {
public:
    AudioFrameQueue() {}

    ~AudioFrameQueue() { clear(); }

    void push(AudioPcmItem&& item) {
        std::size_t itemSize = item.size;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_queue.push_back(std::move(item));
            m_totalByteSize.fetch_add(static_cast<int>(itemSize), std::memory_order_relaxed);
        }
        m_cond.notify_one();
    }

    // Blocking pop: Data or Aborted
    QueuePopResult pop(AudioPcmItem& outItem) {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cond.wait(lock, [this] { return !m_queue.empty() || m_aborted; });
        if (m_aborted || m_queue.empty()) return QueuePopResult::Aborted;

        outItem = std::move(m_queue.front());
        m_queue.pop_front();
        m_totalByteSize.fetch_sub(static_cast<int>(outItem.size), std::memory_order_relaxed);
        return QueuePopResult::Data;
    }

    // Non-blocking: true = moved an item, false = empty/aborted
    bool tryPop(AudioPcmItem& outItem) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_queue.empty() || m_aborted) return false;

        outItem = std::move(m_queue.front());
        m_queue.pop_front();
        m_totalByteSize.fetch_sub(static_cast<int>(outItem.size), std::memory_order_relaxed);
        return true;
    }

    void abort() {
        m_aborted = true;
        m_cond.notify_all();
    }

    void reset() { m_aborted = false; }

    int size() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<int>(m_queue.size());
    }

    int getByteSize() const {
        return m_totalByteSize.load(std::memory_order_relaxed);
    }

    void clear() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            while (!m_queue.empty()) {
                m_queue.pop_front();  // AudioPcmItem destructor frees PCM
            }
            m_totalByteSize.store(0, std::memory_order_relaxed);
        }
        m_cond.notify_all();
    }

private:
    std::list<AudioPcmItem> m_queue;
    std::mutex m_mutex;
    std::condition_variable m_cond;
    std::atomic<bool> m_aborted{false};
    std::atomic<int> m_totalByteSize{0};
};
