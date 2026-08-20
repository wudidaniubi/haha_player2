#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <queue>

#include "DemuxTypes.h"

class AVFrameQueue {
public:
    AVFrameQueue() {}

    ~AVFrameQueue() { clear(); }

    void push(VideoFrameItem&& item) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_queue.push(std::move(item));
        }
        m_cond.notify_one();
    }

    QueuePopResult pop(VideoFrameItem& outItem) {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cond.wait(lock, [this] { return !m_queue.empty() || m_aborted || m_seekRequested; });
        if (m_aborted) return QueuePopResult::Aborted;
        if (m_seekRequested) return QueuePopResult::SeekRequested;
        if (m_queue.empty()) return QueuePopResult::Aborted;

        outItem = std::move(m_queue.front());
        m_queue.pop();
        m_condNotFull.notify_one();
        return QueuePopResult::Data;
    }

    void signalSeekRequested() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_seekRequested = true;
        }
        m_cond.notify_all();
        m_condNotFull.notify_all();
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
        }
        m_cond.notify_all();
        m_condNotFull.notify_all();
    }

    int size() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return (int)m_queue.size();
    }

    QueueWaitResult waitUntilBelow(int maxFrames) {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_condNotFull.wait(lock, [this, maxFrames] {
            return m_aborted || m_seekRequested || (int)m_queue.size() < maxFrames;
        });
        if (m_aborted) return QueueWaitResult::Aborted;
        if (m_seekRequested) return QueueWaitResult::SeekRequested;
        return QueueWaitResult::Ready;
    }

    void clear() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            while (!m_queue.empty()) {
                m_queue.pop();
            }
        }
        m_cond.notify_all();
        m_condNotFull.notify_all();
    }

private:
    std::queue<VideoFrameItem> m_queue;
    std::mutex m_mutex;
    std::condition_variable m_cond;
    std::condition_variable m_condNotFull;
    bool m_aborted{false};
    bool m_seekRequested{false};
};
