#pragma once

// Phase 17A-2 Step 3.2.2: Demux migration types.
// Pure C++ — no Qt dependencies.

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
}

struct AVFormatContext;

// ── Semantic type aliases ──
using SessionId      = uint64_t;
using SeekGeneration = uint64_t;

enum class QueuePopResult { Aborted, SeekRequested, ControlChanged, Data, EndOfStream };
enum class QueueWaitResult { Ready, SeekRequested, Aborted };

enum class PacketItemKind { Data, Flush };

struct PacketItem {
    SessionId      sessionId{};
    SeekGeneration generation{};
    PacketItemKind kind{PacketItemKind::Data};
    AVPacket*      packet{nullptr};

    PacketItem() = default;
    PacketItem(const PacketItem&) = delete;
    PacketItem& operator=(const PacketItem&) = delete;

    PacketItem(PacketItem&& other) noexcept { moveFrom(other); }
    PacketItem& operator=(PacketItem&& other) noexcept {
        if (this != &other) { reset(); moveFrom(other); }
        return *this;
    }
    ~PacketItem() { reset(); }

    void reset() noexcept {
        if (packet) { av_packet_free(&packet); }
    }

    static PacketItem makeData(SessionId sid, SeekGeneration gen, AVPacket* pkt) {
        PacketItem item;
        item.sessionId = sid;
        item.generation = gen;
        item.kind = PacketItemKind::Data;
        item.packet = pkt;
        return item;
    }

    static PacketItem makeFlushMarker() {
        PacketItem item; item.kind = PacketItemKind::Flush; return item;
    }

private:
    void moveFrom(PacketItem& other) noexcept {
        sessionId  = other.sessionId;
        generation = other.generation;
        kind       = other.kind;
        packet     = other.packet;
        other.packet = nullptr;
    }
};

// ── VideoFrame item (move-only RAII) ────────────────────────
enum class FrameItemKind { Data, Flush };
enum class VideoFrameStorage : uint8_t { CpuYuv420p, D3D11Native };

struct VideoFrameItem {
    SessionId          sessionId{};
    SeekGeneration     generation{};
    FrameItemKind      kind{FrameItemKind::Data};
    VideoFrameStorage  storage{VideoFrameStorage::CpuYuv420p};
    AVFrame*           frame{nullptr};

    VideoFrameItem() = default;
    VideoFrameItem(const VideoFrameItem&) = delete;
    VideoFrameItem& operator=(const VideoFrameItem&) = delete;

    VideoFrameItem(VideoFrameItem&& other) noexcept { moveFrom(other); }
    VideoFrameItem& operator=(VideoFrameItem&& other) noexcept {
        if (this != &other) { reset(); moveFrom(other); }
        return *this;
    }
    ~VideoFrameItem() { reset(); }

    void reset() noexcept {
        if (frame) { av_frame_free(&frame); }
    }

    static VideoFrameItem makeData(SessionId sid, SeekGeneration gen, AVFrame* f,
                                    VideoFrameStorage st = VideoFrameStorage::CpuYuv420p) {
        VideoFrameItem item;
        item.sessionId = sid; item.generation = gen;
        item.kind = FrameItemKind::Data; item.frame = f;
        item.storage = st;
        return item;
    }

    static VideoFrameItem makeFlush(SessionId sid, SeekGeneration gen) {
        VideoFrameItem item;
        item.sessionId = sid; item.generation = gen;
        item.kind = FrameItemKind::Flush;
        return item;
    }

private:
    void moveFrom(VideoFrameItem& other) noexcept {
        sessionId  = other.sessionId;
        generation = other.generation;
        kind       = other.kind;
        storage    = other.storage;
        frame      = other.frame;
        other.frame = nullptr;
    }
};

// ── AudioPcm item (move-only, unique_ptr payload) ───────────
struct AudioPcmItem {
    SessionId      sessionId{};
    SeekGeneration generation{};
    int64_t        ptsUs{AV_NOPTS_VALUE};
    int            speedPercent{100};
    std::unique_ptr<uint8_t[]> data;
    std::size_t     size{0};
    std::size_t     readOffset{0};

    AudioPcmItem() = default;
    AudioPcmItem(const AudioPcmItem&) = delete;
    AudioPcmItem& operator=(const AudioPcmItem&) = delete;
    AudioPcmItem(AudioPcmItem&&) noexcept = default;
    AudioPcmItem& operator=(AudioPcmItem&&) noexcept = default;

    static AudioPcmItem makePcm(SessionId sid, SeekGeneration gen, int64_t ptsUs,
                                int speedPct,
                                std::unique_ptr<uint8_t[]> buf, std::size_t sz) {
        AudioPcmItem item;
        item.sessionId = sid; item.generation = gen; item.ptsUs = ptsUs;
        item.speedPercent = speedPct;
        item.data = std::move(buf); item.size = sz; item.readOffset = 0;
        return item;
    }
};

struct DemuxSessionConfig {
    uint64_t sessionId{0};
    int videoStreamIndex{-1};
    int audioStreamIndex{-1};
    double videoTimeBase{0.0};
    double audioTimeBase{0.0};
};

struct DemuxSeekRequest {
    uint64_t sessionId{0};
    uint64_t requestSequence{0};
    int targetSeconds{0};
    uint64_t seekEpoch{0};
    bool pending{false};
};

struct SeekRequest {
    uint64_t sessionId{0};
    uint64_t requestSequence{0};
    int64_t targetUs{0};
};

enum class SeekSubmitStatus { Accepted, SessionMismatch, InvalidState, Busy };

struct SeekSubmitResult {
    SeekSubmitStatus status{SeekSubmitStatus::InvalidState};
    uint64_t requestSequence{0};
    int64_t targetUs{0};
    bool accepted() const { return status == SeekSubmitStatus::Accepted; }
};

struct SeekExecutionResult {
    uint64_t sessionId{0};
    uint64_t requestSequence{0};
    int64_t targetUs{0};
    int ffmpegRet{0};
    bool succeeded{false};
    bool aborted{false};
};

struct DemuxSeekOutcome {
    bool handled{false};
    bool succeeded{false};
    bool aborted{false};
};

class ISeekExecutionHooks {
public:
    virtual ~ISeekExecutionHooks() = default;
    virtual bool enterSeekSafePoint(const SeekRequest& request) = 0;
    virtual void leaveSeekSafePoint(const SeekRequest& request) = 0;
    virtual void flushVideoCodec(const SeekRequest& request) = 0;
    virtual void flushAudioCodec(const SeekRequest& request) = 0;
    virtual void resetAudioClockUs(int64_t targetUs) = 0;
    virtual void setAudioClipTargetUs(int64_t targetUs) = 0;
    virtual void setSeekFlushing(bool flushing) = 0;
};

struct DemuxCallbacks {
    // Synchronous: execute complete old seek transaction.
    // Called from Core demux thread. Returns outcome.
    std::function<DemuxSeekOutcome(
        uint64_t sessionId,
        AVFormatContext* formatContext
    )> processPendingSeek;
};

struct DemuxTask {
    uint64_t sessionId{0};
    DemuxSessionConfig config;
    DemuxCallbacks callbacks;
    std::atomic<bool> abortRequested{false};
    std::thread thread;
};
