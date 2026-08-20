#include "VodController.h"
#include "PlayerCore.h"
#include "Logger.h"
#include <QDebug>

Q_LOGGING_CATEGORY(lcDemux, "media.demux")
#define lcVod lcDemux

void VodController::scanToAV1Keyframe(AVFormatContext* ctx)
{
    if (!ctx || m_videoStreamIdx < 0) return;
    AVPacket* pkt = av_packet_alloc();
    int n = 0;
    while (n++ < 300 && m_core->isSessionActive() && !m_playbackAbortRequested) {
        if (av_read_frame(ctx, pkt) < 0) break;
        if (pkt->stream_index == m_videoStreamIdx && (pkt->flags & AV_PKT_FLAG_KEY)) {
            AVPacket* push = av_packet_clone(pkt);
            if (push) m_core->videoPacketQueue().push(push);
            break;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
}

void VodController::runDemux()
{
    qCDebug(lcVod) << "▶️ [Demux线程] 已启动";

    AVFormatContext* myFmtCtx = m_borrowedFormatCtx;
    if (!myFmtCtx) return;
    scanToAV1Keyframe(myFmtCtx);

    AVPacket* packet = av_packet_alloc();
    bool eofSent = false;
    double audioTB = m_audioTimeBase;

    while (m_core->isSessionActive() && m_borrowedFormatCtx == myFmtCtx) {
        if (m_playbackAbortRequested) break;

        if (m_isSeeking) {
            const int processingTarget = m_seekTargetSeconds.load();
            const int requestSeq = m_diagSeekRequestSeq.load();

            m_seekFlushing = true;
            Sleep(30);

            if (m_videoCodecCtx) { std::lock_guard<std::mutex> lock(m_videoDecodeMutex); avcodec_flush_buffers(m_videoCodecCtx); }
            if (m_audioCodecCtx) { std::lock_guard<std::mutex> lock(m_audioDecodeMutex); avcodec_flush_buffers(m_audioCodecCtx); }
            m_core->videoPacketQueue().clear();
            m_core->audioPacketQueue().clear();
            m_videoFrameQueue.clear();
            m_audioQueue.clear();
            eofSent = false;
            m_core->videoPacketQueue().reset();
            m_core->audioPacketQueue().reset();

            int seekTarget = processingTarget;
            int64_t seekTargetPos = (int64_t)seekTarget * AV_TIME_BASE;
            if (m_audioDevice) m_audioDevice->resetAudioTime(seekTarget);

            int seekRet = avformat_seek_file(myFmtCtx, -1, INT64_MIN, seekTargetPos, INT64_MAX, AVSEEK_FLAG_BACKWARD);

            Logger::info(LogCategory::Vod,
                "SEEK_EXECUTED seekEpoch=%llu reqSeq=%d target=%d ret=%d",
                (unsigned long long)m_seekEpoch.load(), requestSeq, seekTarget, seekRet);

            if (seekRet >= 0) {
                scanToAV1Keyframe(myFmtCtx);
                m_clipTargetSeconds.store((double)seekTarget);
                m_audioClipping.store(true);
            } else {
                m_clipTargetSeconds.store(0.0);
                m_audioClipping.store(false);
            }

            m_seekFlushing.store(false);
            m_isSeeking.store(false);
            continue;
        }

        if (m_core->isPaused()) { Sleep(10); continue; }
        if (m_core->videoPacketQueue().getByteSize() >= 15 * 1024 * 1024)
            m_core->videoPacketQueue().waitUntilBelow(15 * 1024 * 1024);
        if (m_core->audioPacketQueue().getByteSize() >= 1 * 1024 * 1024)
            m_core->audioPacketQueue().waitUntilBelow(1 * 1024 * 1024);
        if (m_playbackAbortRequested) break;

        int ret = av_read_frame(myFmtCtx, packet);

        if (ret < 0) {
            if (ret == AVERROR_EOF && !eofSent) {
                eofSent = true;
                m_core->videoPacketQueue().push(s_flushPktMarker);
                m_core->audioPacketQueue().push(s_flushPktMarker);
                qCDebug(lcVod) << "📨 [Demux] EOF 冲水包入队，休眠";
                while (m_core->isSessionActive() && m_borrowedFormatCtx == myFmtCtx && !m_isSeeking && !m_playbackAbortRequested)
                    Sleep(100);
                if (m_playbackAbortRequested) break;
                continue;
            }
            if (m_playbackAbortRequested) break;
            Sleep(50);
            continue;
        }

        if (packet->stream_index == m_videoStreamIdx) {
            AVPacket* pushPkt = av_packet_clone(packet);
            if (pushPkt) m_core->videoPacketQueue().push(pushPkt);
        } else if (packet->stream_index == m_audioStreamIdx) {
            AVPacket* pushPkt = av_packet_clone(packet);
            if (pushPkt) m_core->audioPacketQueue().push(pushPkt);
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    qCDebug(lcVod) << "⏹️ [Demux线程] 安全退出！";
}
