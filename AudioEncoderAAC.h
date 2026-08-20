#pragma once
#include <vector>
#include <cstdint>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
#include <libavutil/frame.h>
}

// FFmpeg AAC 编码器: interleaved float32 → FLTP AAC packets
class AudioEncoderAAC {
public:
    AudioEncoderAAC();
    ~AudioEncoderAAC();

    bool open(int sampleRate, int channels);
    void close();

    // pcmData: 来自 WASAPI readPCM 的 interleaved float32
    // pcmBytes: readPCM 返回的字节数
    // 返回本次产出的 packet 数量，<0 表示错误
    int encodePCM(const uint8_t* pcmData, int pcmBytes,
                  std::vector<AVPacket*>& outPackets);

    // 补零编码不足一帧的缓存 + 冲空编码器
    int flush(std::vector<AVPacket*>& outPackets);

    int frameSize() const { return m_frameSize; }
    const AVCodecContext* codecCtx() const { return m_ctx; }

private:
    AVCodecContext* m_ctx = nullptr;
    SwrContext*     m_swr = nullptr;
    AVChannelLayout m_chLayout = {};
    std::vector<float> m_pcmCache;  // interleaved float32
    int64_t m_pts = 0;
    int m_sampleRate = 48000;
    int m_channels = 2;
    int m_frameSize = 1024;
    AVSampleFormat m_encoderFmt = AV_SAMPLE_FMT_FLTP;

    bool sendFrame(const float* interleaved, int samplesPerChannel);
    std::vector<AVPacket*> collect();
};
