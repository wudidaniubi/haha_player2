#pragma once
#include <queue>
#include <mutex>

extern "C" {
#include <libavcodec/packet.h>
}

// 线程安全 AVPacket* 队列。push 接管所有权，pop 后调用者负责 av_packet_free
class AudioPacketQueue {
public:
    void push(AVPacket* pkt) {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_q.push(pkt);
    }

    bool pop(AVPacket*& out) {
        std::lock_guard<std::mutex> lk(m_mtx);
        if (m_q.empty()) return false;
        out = m_q.front();
        m_q.pop();
        return true;
    }

    int approxSize() {
        std::lock_guard<std::mutex> lk(m_mtx);
        return (int)m_q.size();
    }

    void clear() {
        std::lock_guard<std::mutex> lk(m_mtx);
        while (!m_q.empty()) {
            AVPacket* pkt = m_q.front();
            m_q.pop();
            av_packet_free(&pkt);
        }
    }

private:
    std::mutex m_mtx;
    std::queue<AVPacket*> m_q;
};
