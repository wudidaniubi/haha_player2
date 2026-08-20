#include "AudioEncoderAAC.h"
#include "Logger.h"
#include <cstdio>
#include <cstring>

extern "C" {
#include <libavutil/opt.h>
}

AudioEncoderAAC::AudioEncoderAAC() {}
AudioEncoderAAC::~AudioEncoderAAC() { close(); }

bool AudioEncoderAAC::open(int sampleRate, int channels)
{
    m_sampleRate = sampleRate;
    m_channels   = channels;

    // 1. 编码器
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!codec) { Logger::error("AAC: encoder not found\n"); return false; }

    // 2. 优先 FLTP，否则用编码器列表第一个
    m_encoderFmt = AV_SAMPLE_FMT_FLTP;
    if (codec->sample_fmts) {
        bool found = false;
        for (const AVSampleFormat* f = codec->sample_fmts; *f != AV_SAMPLE_FMT_NONE; ++f) {
            if (*f == AV_SAMPLE_FMT_FLTP) { found = true; break; }
        }
        if (!found)
            m_encoderFmt = codec->sample_fmts[0];
    }

    // 3. 分配上下文
    m_ctx = avcodec_alloc_context3(codec);
    if (!m_ctx) { Logger::error("AAC: alloc context failed\n"); return false; }

    m_ctx->sample_rate = sampleRate;
    m_ctx->bit_rate    = 128000;
    m_ctx->sample_fmt  = m_encoderFmt;
    m_ctx->time_base   = {1, sampleRate};

    av_channel_layout_default(&m_chLayout, channels);
    int ret = av_channel_layout_copy(&m_ctx->ch_layout, &m_chLayout);
    if (ret < 0) {
        char err[256]; av_strerror(ret, err, sizeof(err));
        Logger::error(LogCategory::Audio, "AAC: ch_layout_copy failed: %s\n", err);
        avcodec_free_context(&m_ctx);
        return false;
    }

    // 4. 打开编码器
    ret = avcodec_open2(m_ctx, codec, nullptr);
    if (ret < 0) {
        char err[256]; av_strerror(ret, err, sizeof(err));
        Logger::error(LogCategory::Audio, "AAC: avcodec_open2 failed: %s\n", err);
        avcodec_free_context(&m_ctx);
        return false;
    }

    m_frameSize = m_ctx->frame_size;
    Logger::info(LogCategory::Audio, "AAC encoder opened: %s, sample_fmt=%s, frame_size=%d\n",
           codec->name, av_get_sample_fmt_name(m_encoderFmt), m_frameSize);

    // 5. SwrContext: FLT (interleaved) → FLTP (planar)
    ret = swr_alloc_set_opts2(&m_swr,
        &m_chLayout, m_encoderFmt, sampleRate,   // out: planar
        &m_chLayout, AV_SAMPLE_FMT_FLT, sampleRate, // in: interleaved
        0, nullptr);
    if (ret < 0) {
        char err[256]; av_strerror(ret, err, sizeof(err));
        Logger::error(LogCategory::Audio, "AAC: swr_alloc_set_opts2 failed: %s\n", err);
        avcodec_free_context(&m_ctx);
        return false;
    }

    ret = swr_init(m_swr);
    if (ret < 0) {
        char err[256]; av_strerror(ret, err, sizeof(err));
        Logger::error(LogCategory::Audio, "AAC: swr_init failed: %s\n", err);
        swr_free(&m_swr);
        avcodec_free_context(&m_ctx);
        return false;
    }

    return true;
}

bool AudioEncoderAAC::sendFrame(const float* interleaved, int samplesPerChannel)
{
    // 分配 planar AVFrame
    AVFrame* frame = av_frame_alloc();
    if (!frame) return false;

    frame->format     = m_encoderFmt;
    frame->nb_samples = samplesPerChannel;
    frame->sample_rate = m_sampleRate;

    int ret = av_channel_layout_copy(&frame->ch_layout, &m_chLayout);
    if (ret < 0) { av_frame_free(&frame); return false; }

    ret = av_frame_get_buffer(frame, 0);
    if (ret < 0) {
        char err[256]; av_strerror(ret, err, sizeof(err));
        Logger::error(LogCategory::Audio, "AAC: av_frame_get_buffer failed: %s\n", err);
        av_frame_free(&frame); return false;
    }

    // swr_convert 直接输出到 AVFrame->data（planar）
    const uint8_t* inData = reinterpret_cast<const uint8_t*>(interleaved);
    ret = swr_convert(m_swr, frame->data, samplesPerChannel,
                      &inData, samplesPerChannel);
    if (ret < 0) {
        char err[256]; av_strerror(ret, err, sizeof(err));
        Logger::error(LogCategory::Audio, "AAC: swr_convert failed: %s\n", err);
        av_frame_free(&frame); return false;
    }

    frame->pts = m_pts;
    m_pts += samplesPerChannel;

    ret = avcodec_send_frame(m_ctx, frame);
    av_frame_free(&frame);

    if (ret == AVERROR(EAGAIN)) return false;
    if (ret < 0) {
        char err[256]; av_strerror(ret, err, sizeof(err));
        Logger::error(LogCategory::Audio, "AAC: send_frame failed: %s\n", err);
        return false;
    }
    return true;
}

std::vector<AVPacket*> AudioEncoderAAC::collect()
{
    std::vector<AVPacket*> pkts;
    while (true) {
        AVPacket* pkt = av_packet_alloc();
        int ret = avcodec_receive_packet(m_ctx, pkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
            av_packet_free(&pkt); break;
        }
        if (ret < 0) {
            char err[256]; av_strerror(ret, err, sizeof(err));
            Logger::error(LogCategory::Audio, "AAC: receive_packet failed: %s\n", err);
            av_packet_free(&pkt); break;
        }
        pkts.push_back(pkt);
    }
    return pkts;
}

int AudioEncoderAAC::encodePCM(const uint8_t* pcmData, int pcmBytes,
                                std::vector<AVPacket*>& outPackets)
{
    if (!m_ctx || !pcmData || pcmBytes <= 0) return -1;

    int numFloats = pcmBytes / (int)sizeof(float);
    const float* src = reinterpret_cast<const float*>(pcmData);
    m_pcmCache.insert(m_pcmCache.end(), src, src + numFloats);

    int produced = 0;
    int needed = m_frameSize * m_channels;

    while ((int)m_pcmCache.size() >= needed) {
        if (sendFrame(m_pcmCache.data(), m_frameSize)) {
            auto pkts = collect();
            for (AVPacket* p : pkts) { outPackets.push_back(p); }
            produced += (int)pkts.size();
            m_pcmCache.erase(m_pcmCache.begin(), m_pcmCache.begin() + needed);
        } else {
            break;  // EAGAIN or error, retry next call
        }
    }

    return produced;
}

int AudioEncoderAAC::flush(std::vector<AVPacket*>& outPackets)
{
    int produced = 0;
    int needed = m_frameSize * m_channels;

    // 缓存不足一帧：补零编码
    if (!m_pcmCache.empty()) {
        m_pcmCache.resize(needed, 0.0f);
        if (sendFrame(m_pcmCache.data(), m_frameSize)) {
            auto pkts = collect();
            for (AVPacket* p : pkts) { outPackets.push_back(p); }
            produced += (int)pkts.size();
        }
        m_pcmCache.clear();
    }

    // 冲空编码器
    int ret = avcodec_send_frame(m_ctx, nullptr);
    if (ret < 0 && ret != AVERROR_EOF) {
        char err[256]; av_strerror(ret, err, sizeof(err));
        Logger::error(LogCategory::Audio, "AAC: flush send_frame failed: %s\n", err);
    }

    auto pkts = collect();
    for (AVPacket* p : pkts) { outPackets.push_back(p); }
    produced += (int)pkts.size();

    return produced;
}

void AudioEncoderAAC::close()
{
    if (m_swr) { swr_free(&m_swr); m_swr = nullptr; }
    if (m_ctx) { avcodec_free_context(&m_ctx); m_ctx = nullptr; }
    av_channel_layout_uninit(&m_chLayout);
    m_pcmCache.clear();
    m_pts = 0;
}
