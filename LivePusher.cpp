#include "LivePusher.h"
#include "Logger.h"
#include <cstdio>
#include <chrono>

LivePusher::LivePusher() {}
LivePusher::~LivePusher() { close(); }

int LivePusher::interruptCb(void* opaque) {
    auto* self = static_cast<LivePusher*>(opaque);
    if (!self || self->m_openStartUs == 0) return 0;
    auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (nowUs - self->m_openStartUs > 3000000) {  // 3 秒超时
        Logger::error(LogCategory::Pusher, "LivePusher: open timeout\n");
        return 1;
    }
    return 0;
}

bool LivePusher::open(const std::string& url,
                      const AVCodecContext* videoCtx,
                      const AVCodecContext* audioCtx)
{
    m_vTimeBase = videoCtx->time_base;

    avformat_alloc_output_context2(&m_fmtCtx, nullptr, "flv", url.c_str());
    if (!m_fmtCtx) { Logger::error("LivePusher: alloc format failed\n"); return false; }

    // Video stream
    m_vStream = avformat_new_stream(m_fmtCtx, nullptr);
    avcodec_parameters_from_context(m_vStream->codecpar, videoCtx);
    m_vStream->time_base = {1, 1000};

    // Audio stream (optional)
    if (audioCtx) {
        m_aStream = avformat_new_stream(m_fmtCtx, nullptr);
        avcodec_parameters_from_context(m_aStream->codecpar, audioCtx);
        m_aStream->time_base = {1, 1000};
        m_aTimeBase = audioCtx->time_base;
    }

    // Low latency
    m_fmtCtx->flags |= AVFMT_FLAG_FLUSH_PACKETS | AVFMT_FLAG_NOBUFFER;
    m_fmtCtx->max_delay = 0;

    // 设置 3 秒超时 interrupt callback
    m_openStartUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    m_fmtCtx->interrupt_callback.callback = interruptCb;
    m_fmtCtx->interrupt_callback.opaque = this;

    if (avio_open(&m_fmtCtx->pb, url.c_str(), AVIO_FLAG_WRITE) < 0) {
        m_fmtCtx->interrupt_callback = {nullptr, nullptr};
        m_openStartUs = 0;
        Logger::error(LogCategory::Pusher, "LivePusher: avio_open failed\n"); return false;
    }
    if (avformat_write_header(m_fmtCtx, nullptr) < 0) {
        m_fmtCtx->interrupt_callback = {nullptr, nullptr};
        m_openStartUs = 0;
        Logger::error(LogCategory::Pusher, "LivePusher: write header failed\n"); return false;
    }

    // 连接成功，清除超时
    m_fmtCtx->interrupt_callback = {nullptr, nullptr};
    m_openStartUs = 0;
    m_open = true;

    Logger::info(LogCategory::Pusher, "LivePusher: write_header OK, video stream=%d",
           m_vStream->index);
    if (m_aStream) Logger::info(", audio stream=%d", m_aStream->index);
    Logger::info(", open %s\n", url.c_str());
    return true;
}

bool LivePusher::pushVideoPacket(AVPacket* pkt)
{
    if (!m_open || !pkt) return false;

    AVPacket* clone = av_packet_clone(pkt);
    if (!clone) return false;

    clone->stream_index = m_vStream->index;
    av_packet_rescale_ts(clone, m_vTimeBase, m_vStream->time_base);

    if (++m_vPktCount % 30 == 1) {
        Logger::debug(LogCategory::Pusher, "video pkt#%lld pts=%lld dts=%lld size=%d key=%d\n",
               m_vPktCount, clone->pts, clone->dts, clone->size,
               !!(clone->flags & AV_PKT_FLAG_KEY));
    }
    if (clone->flags & AV_PKT_FLAG_KEY) {
        Logger::debug(LogCategory::Pusher, "VIDEO KEYFRAME pts=%lld dts=%lld size=%d\n",
               clone->pts, clone->dts, clone->size);
    }

    int ret = av_interleaved_write_frame(m_fmtCtx, clone);
    if (ret >= 0 && m_fmtCtx->pb)
        avio_flush(m_fmtCtx->pb);

    av_packet_free(&clone);
    return ret >= 0;
}

bool LivePusher::pushAudioPacket(AVPacket* pkt)
{
    if (!m_open || !pkt || !m_aStream) return false;

    // 丢弃 AAC encoder priming (pts < 0)
    if (pkt->pts < 0 || pkt->dts < 0) return false;

    AVPacket* clone = av_packet_clone(pkt);
    if (!clone) return false;

    clone->stream_index = m_aStream->index;
    av_packet_rescale_ts(clone, m_aTimeBase, m_aStream->time_base);

    if (++m_aPktCount % 100 == 1) {
        Logger::debug(LogCategory::Pusher, "audio pkt#%lld pts=%lld dts=%lld size=%d\n",
               m_aPktCount, clone->pts, clone->dts, clone->size);
    }

    int ret = av_interleaved_write_frame(m_fmtCtx, clone);
    if (ret >= 0 && m_fmtCtx->pb)
        avio_flush(m_fmtCtx->pb);

    av_packet_free(&clone);
    return ret >= 0;
}

void LivePusher::close()
{
    if (!m_open) return;
    av_write_trailer(m_fmtCtx);
    avio_closep(&m_fmtCtx->pb);
    avformat_free_context(m_fmtCtx);
    m_fmtCtx = nullptr;
    m_vStream = nullptr;
    m_aStream = nullptr;
    m_open = false;
    Logger::info(LogCategory::Pusher, "LivePusher: closed\n");
}
