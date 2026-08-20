#pragma once
#include <array>
#include <cstdint>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}

struct HDRParams {
    std::array<float, 9> shaderMat;
    float bright = 0.0f;
    float contrast = 1.0f;
    float maxCLL = 1000.0f;
    bool isHdr = false;
};

HDRParams detectHDR(const AVCodecContext* codecCtx, const AVCodecParameters* videoPar,
                    AVFormatContext* fmtCtx, int videoStreamIdx);
