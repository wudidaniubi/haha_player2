#pragma once
#include <string>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}

// RTMP 推流: FLV muxer + avio. 支持 H264 视频 + AAC 音频合流
class LivePusher {
public:
    LivePusher();
    ~LivePusher();

    bool open(const std::string& rtmpUrl,
              const AVCodecContext* videoCtx,
              const AVCodecContext* audioCtx = nullptr);
    void close();

    bool pushVideoPacket(AVPacket* pkt);  // caller free after
    bool pushAudioPacket(AVPacket* pkt);  // caller free after
    bool isOpen() const { return m_open; }

private:
    AVFormatContext* m_fmtCtx = nullptr;
    AVStream* m_vStream = nullptr;
    AVStream* m_aStream = nullptr;
    AVRational m_vTimeBase = {1, 30};
    AVRational m_aTimeBase = {1, 48000};
    int64_t m_vPktCount = 0;
    int64_t m_aPktCount = 0;
    int64_t m_openStartUs = 0;
    bool m_open = false;

    static int interruptCb(void* opaque);
};
