#pragma once

#include "AVPacketQueue.h"
#include <atomic>
#include <cstdint>

// ── M1: Thin wrapper + zero-behavior atomic statistics ─────────────

struct TrackBufferStats {
    int currentBytes{0};
    int packetCount{0};
    std::uint64_t peakBytes{0};
    std::uint64_t pushCount{0};
    std::uint64_t pushBytes{0};
    std::uint64_t popCount{0};
    std::uint64_t popBytes{0};
};

class AudioTrackBuffer {
public:
    void push(PacketItem&& item) {
        int pktSize = (item.kind == PacketItemKind::Data && item.packet) ? item.packet->size : 0;
        const int bytesAfter = m_queue.pushAndGetByteSize(std::move(item));
        m_pushCount.fetch_add(1, std::memory_order_relaxed);
        m_pushBytes.fetch_add(static_cast<std::uint64_t>(pktSize), std::memory_order_relaxed);
        updatePeak(static_cast<std::uint64_t>(bytesAfter));
    }
    QueuePopResult pop(PacketItem& outItem) {
        const auto result = m_queue.pop(outItem);
        if (result == QueuePopResult::Data && outItem.packet) {
            m_popCount.fetch_add(1, std::memory_order_relaxed);
            m_popBytes.fetch_add(static_cast<std::uint64_t>(outItem.packet->size), std::memory_order_relaxed);
        }
        return result;
    }
    void abort()                                   { m_queue.abort(); }
    void reset()                                   { m_queue.reset(); }
    void signalSeekRequested()                     { m_queue.signalSeekRequested(); }
    void signalControlChanged()                    { m_queue.signalControlChanged(); }
    AVPacketQueue::ControlWaitResult waitControlOrInterrupt() { return m_queue.waitControlOrInterrupt(); }
    void signalEndOfStream()                       { m_queue.signalEndOfStream(); }
    bool isEOF() const                             { return m_queue.isEOF(); }
    int size() const                               { return m_queue.size(); }
    int getByteSize() const                        { return m_queue.getByteSize(); }
    QueueWaitResult waitUntilBelow(int maxBytes)   { return m_queue.waitUntilBelow(maxBytes); }
    void clear()                                   { m_queue.clear(); }

    // ── M1 statistics (atomic, relaxed — diagnostic only) ────────
    std::uint64_t peakBytes() const noexcept { return m_peakBytes.load(std::memory_order_relaxed); }
    std::uint64_t pushCount() const noexcept { return m_pushCount.load(std::memory_order_relaxed); }
    std::uint64_t pushBytes() const noexcept { return m_pushBytes.load(std::memory_order_relaxed); }
    std::uint64_t popCount()  const noexcept { return m_popCount.load(std::memory_order_relaxed); }
    std::uint64_t popBytes()  const noexcept { return m_popBytes.load(std::memory_order_relaxed); }

    TrackBufferStats statistics() const noexcept {
        TrackBufferStats s;
        s.currentBytes = m_queue.getByteSize();
        s.packetCount  = m_queue.size();
        s.peakBytes    = peakBytes();
        s.pushCount    = pushCount();
        s.pushBytes    = pushBytes();
        s.popCount     = popCount();
        s.popBytes     = popBytes();
        return s;
    }

    void resetStatistics() noexcept {
        m_peakBytes.store(0, std::memory_order_relaxed);
        m_pushCount.store(0, std::memory_order_relaxed);
        m_pushBytes.store(0, std::memory_order_relaxed);
        m_popCount.store(0, std::memory_order_relaxed);
        m_popBytes.store(0, std::memory_order_relaxed);
    }

private:
    AVPacketQueue m_queue;
    std::atomic<std::uint64_t> m_peakBytes{0};
    std::atomic<std::uint64_t> m_pushCount{0};
    std::atomic<std::uint64_t> m_pushBytes{0};
    std::atomic<std::uint64_t> m_popCount{0};
    std::atomic<std::uint64_t> m_popBytes{0};

    void updatePeak(std::uint64_t bytes) noexcept {
        auto prev = m_peakBytes.load(std::memory_order_relaxed);
        while (bytes > prev && !m_peakBytes.compare_exchange_weak(prev, bytes, std::memory_order_relaxed))
            ;
    }
};

class VideoTrackBuffer {
public:
    void push(PacketItem&& item) {
        int pktSize = (item.kind == PacketItemKind::Data && item.packet) ? item.packet->size : 0;
        const int bytesAfter = m_queue.pushAndGetByteSize(std::move(item));
        m_pushCount.fetch_add(1, std::memory_order_relaxed);
        m_pushBytes.fetch_add(static_cast<std::uint64_t>(pktSize), std::memory_order_relaxed);
        updatePeak(static_cast<std::uint64_t>(bytesAfter));
    }
    QueuePopResult pop(PacketItem& outItem) {
        const auto result = m_queue.pop(outItem);
        if (result == QueuePopResult::Data && outItem.packet) {
            m_popCount.fetch_add(1, std::memory_order_relaxed);
            m_popBytes.fetch_add(static_cast<std::uint64_t>(outItem.packet->size), std::memory_order_relaxed);
        }
        return result;
    }
    void abort()                                   { m_queue.abort(); }
    void reset()                                   { m_queue.reset(); }
    void signalSeekRequested()                     { m_queue.signalSeekRequested(); }
    void signalEndOfStream()                       { m_queue.signalEndOfStream(); }
    bool isEOF() const                             { return m_queue.isEOF(); }
    int size() const                               { return m_queue.size(); }
    int getByteSize() const                        { return m_queue.getByteSize(); }
    QueueWaitResult waitUntilBelow(int maxBytes)   { return m_queue.waitUntilBelow(maxBytes); }
    void clear()                                   { m_queue.clear(); }

    // No signalControlChanged — video-only track

    // ── M1 statistics ──────────────────────────────────────────
    std::uint64_t peakBytes() const noexcept { return m_peakBytes.load(std::memory_order_relaxed); }
    std::uint64_t pushCount() const noexcept { return m_pushCount.load(std::memory_order_relaxed); }
    std::uint64_t pushBytes() const noexcept { return m_pushBytes.load(std::memory_order_relaxed); }
    std::uint64_t popCount()  const noexcept { return m_popCount.load(std::memory_order_relaxed); }
    std::uint64_t popBytes()  const noexcept { return m_popBytes.load(std::memory_order_relaxed); }

    TrackBufferStats statistics() const noexcept {
        TrackBufferStats s;
        s.currentBytes = m_queue.getByteSize();
        s.packetCount  = m_queue.size();
        s.peakBytes    = peakBytes();
        s.pushCount    = pushCount();
        s.pushBytes    = pushBytes();
        s.popCount     = popCount();
        s.popBytes     = popBytes();
        return s;
    }

    void resetStatistics() noexcept {
        m_peakBytes.store(0, std::memory_order_relaxed);
        m_pushCount.store(0, std::memory_order_relaxed);
        m_pushBytes.store(0, std::memory_order_relaxed);
        m_popCount.store(0, std::memory_order_relaxed);
        m_popBytes.store(0, std::memory_order_relaxed);
    }

private:
    AVPacketQueue m_queue;
    std::atomic<std::uint64_t> m_peakBytes{0};
    std::atomic<std::uint64_t> m_pushCount{0};
    std::atomic<std::uint64_t> m_pushBytes{0};
    std::atomic<std::uint64_t> m_popCount{0};
    std::atomic<std::uint64_t> m_popBytes{0};

    void updatePeak(std::uint64_t bytes) noexcept {
        auto prev = m_peakBytes.load(std::memory_order_relaxed);
        while (bytes > prev && !m_peakBytes.compare_exchange_weak(prev, bytes, std::memory_order_relaxed))
            ;
    }
};
