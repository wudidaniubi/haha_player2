#include "VideoEncoderH264.h"
#include "Logger.h"
#include <cstdio>
extern "C" {
#include <libavutil/pixdesc.h>
}

VideoEncoderH264::VideoEncoderH264() {}
VideoEncoderH264::~VideoEncoderH264() { close(); }

bool VideoEncoderH264::open(int w, int h, int fps, int bitrate,
                            H264EncoderType type, AVPixelFormat inputFmt,
                            int gopSize)
{
    m_type = type;
    m_fps = fps;
    m_inputFmt = inputFmt;

    // 1. 选择编码器
    const AVCodec* codec = nullptr;
    if (type == H264EncoderType::NVENC) {
        codec = avcodec_find_encoder_by_name("h264_nvenc");
        if (!codec) { Logger::error("Enc: h264_nvenc not found\n"); return false; }
    } else {
        codec = avcodec_find_encoder_by_name("libx264");
        if (!codec) {
            codec = avcodec_find_encoder(AV_CODEC_ID_H264);
        }
        if (!codec) { Logger::error("Enc: no H264 encoder found\n"); return false; }
    }

    // 2. 分配上下文
    m_ctx = avcodec_alloc_context3(codec);

    // 3. 公共参数
    m_ctx->width = w; m_ctx->height = h;
    m_ctx->time_base = {1, fps};
    m_ctx->framerate = {fps, 1};
    m_ctx->pix_fmt = m_inputFmt;
    m_ctx->bit_rate = bitrate;
    m_ctx->gop_size = (gopSize > 0) ? gopSize : fps;
    m_ctx->max_b_frames = 0;
    m_ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    // 4. NVENC 专用参数（低延迟）
    AVDictionary* opts = nullptr;
    if (type == H264EncoderType::NVENC) {
        av_dict_set(&opts, "preset", "p1", 0);
        av_dict_set(&opts, "tune", "ull", 0);
        av_dict_set(&opts, "rc", "cbr", 0);
        av_dict_set(&opts, "zerolatency", "1", 0);
        av_dict_set(&opts, "rc-lookahead", "0", 0);
        av_dict_set(&opts, "delay", "0", 0);
    }

    // 5. 打开编码器
    int ret = avcodec_open2(m_ctx, codec, &opts);
    av_dict_free(&opts);

    if (ret < 0) {
        char err[256];
        av_strerror(ret, err, sizeof(err));
        Logger::error("Enc: avcodec_open2 failed: %s\n", err);
        avcodec_free_context(&m_ctx);
        return false;
    }

    Logger::info("Encoder opened: %s, input format: %s\n",
           codec->name, av_get_pix_fmt_name(m_inputFmt));

    // 6. 提取 codecpar + extradata 检查
    AVCodecParameters* par = avcodec_parameters_alloc();
    avcodec_parameters_from_context(par, m_ctx);
    m_par = par;
    if (m_par->extradata && m_par->extradata_size > 0) {
        Logger::info("VideoEncoderH264: extradata %d bytes (SPS/PPS OK)\n", m_par->extradata_size);
    } else {
        Logger::info("VideoEncoderH264: WARNING extradata empty, SPS/PPS missing\n");
    }
    Logger::info("VideoEncoderH264: %dx%d %dfps %dkbps OK\n", w, h, fps, bitrate/1000);
    return true;
}

std::vector<AVPacket*> VideoEncoderH264::encode(AVFrame* yuvFrame)
{
    if (!m_ctx || !yuvFrame) return {};
    avcodec_send_frame(m_ctx, yuvFrame);
    return collect();
}

std::vector<AVPacket*> VideoEncoderH264::drain()
{
    if (m_ctx) avcodec_send_frame(m_ctx, nullptr);
    return collect();
}

std::vector<AVPacket*> VideoEncoderH264::collect()
{
    std::vector<AVPacket*> pkts;
    while (true) {
        AVPacket* pkt = av_packet_alloc();
        int ret = avcodec_receive_packet(m_ctx, pkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) { av_packet_free(&pkt); break; }
        if (ret < 0) { av_packet_free(&pkt); break; }
        // PTS/DTS already set by encoder (propagated from input AVFrame.pts)
        pkts.push_back(pkt);
    }
    return pkts;
}

void VideoEncoderH264::close()
{
    if (m_ctx) avcodec_free_context(&m_ctx);
    if (m_par) avcodec_parameters_free(&m_par);
    m_ctx = nullptr; m_par = nullptr;
}
