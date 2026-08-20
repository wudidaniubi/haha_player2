#pragma once
#include <vector>
#include <cstdint>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
}

enum class H264EncoderType { X264, NVENC };

// H264 YUV420P 编码器, 返回 AVPacket 列表供推流
class VideoEncoderH264 {
public:
    VideoEncoderH264();
    ~VideoEncoderH264();

    bool open(int w, int h, int fps, int bitrate,
              H264EncoderType type = H264EncoderType::X264,
              AVPixelFormat inputFmt = AV_PIX_FMT_YUV420P,
              int gopSize = 0);
    void close();
    std::vector<AVPacket*> encode(AVFrame* yuvFrame);  // frame→packets, caller free
    std::vector<AVPacket*> drain();
    int64_t nextPts() { return m_frameCount++; }
    const AVCodecContext* codecCtx() const { return m_ctx; }
    const AVCodecParameters* codecpar() const { return m_par; }
    AVRational timeBase() const { return {1, m_fps}; }

private:
    AVCodecContext* m_ctx = nullptr;
    AVCodecParameters* m_par = nullptr;
    int64_t m_frameCount = 0;
    int m_fps = 30;
    H264EncoderType m_type = H264EncoderType::X264;
    AVPixelFormat m_inputFmt = AV_PIX_FMT_YUV420P;

    std::vector<AVPacket*> collect();
};
