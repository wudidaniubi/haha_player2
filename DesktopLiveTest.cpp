// Phase 5B-Latency v2: steady_clock 帧率控制 + 非阻塞采集 + Perf 修复
#include "DesktopCaptureDXGI.h"
#include "VideoEncoderH264.h"
#include "LivePusher.h"
#include <cstdio>
#include <cstring>
#include <vector>
#include <algorithm>
#include <chrono>
#include <thread>
#include <windows.h>

extern "C" {
#include <libswscale/swscale.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
}

// 必须在 #include <windows.h> 之后
#pragma comment(lib, "winmm.lib")

using Clock     = std::chrono::steady_clock;
using TimePoint = Clock::time_point;
using Us        = std::chrono::microseconds;
using Ms        = std::chrono::milliseconds;

static volatile LONG g_running = 1;
static BOOL WINAPI onCtrl(DWORD) { g_running = 0; return TRUE; }

static inline int64_t toUs(TimePoint t, TimePoint start) {
    return std::chrono::duration_cast<Us>(t - start).count();
}

int main()
{
    timeBeginPeriod(1);
    setvbuf(stdout, nullptr, _IONBF, 0);
    printf("=== Desktop Live Test (Low Latency v2) ===\n");

    // ── 1. 桌面采集 ──────────────────────────────
    DesktopCaptureDXGI cap;
    if (!cap.open(0)) { printf("DesktopCapture failed\n"); timeEndPeriod(1); return 1; }
    int srcW = cap.width(), srcH = cap.height();
    int encW = 1280, encH = 800;
    printf("DesktopLive: src=%dx%d enc=%dx%d\n", srcW, srcH, encW, encH);

    // ── 2. 编码器 (GOP=15, 4Mbps) ─────────────────
    VideoEncoderH264 venc;
    if (!venc.open(encW, encH, 30, 4000000, H264EncoderType::NVENC,
                   AV_PIX_FMT_NV12, 15))
        { printf("VEnc failed\n"); cap.close(); timeEndPeriod(1); return 1; }

    // ── 3. 推流 ────────────────────────────────────
    LivePusher pusher;
    if (!pusher.open("rtmp://localhost/live/test", venc.codecCtx(), nullptr))
        { printf("RTMP failed\n"); venc.close(); cap.close(); timeEndPeriod(1); return 1; }

    auto startClk = Clock::now();

    // ── 4. sws_scale ──────────────────────────────
    SwsContext* sws = sws_getContext(srcW, srcH, AV_PIX_FMT_BGRA,
                                     encW, encH, AV_PIX_FMT_NV12,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) { pusher.close(); venc.close(); cap.close(); timeEndPeriod(1); return 1; }

    AVFrame* nv12 = av_frame_alloc();
    if (!nv12) { sws_freeContext(sws); pusher.close(); venc.close(); cap.close(); timeEndPeriod(1); return 1; }
    nv12->format = AV_PIX_FMT_NV12;
    nv12->width  = encW;
    nv12->height = encH;
    if (av_frame_get_buffer(nv12, 32) < 0) {
        av_frame_free(&nv12); sws_freeContext(sws);
        pusher.close(); venc.close(); cap.close(); timeEndPeriod(1); return 1;
    }

    // ── 5. BGRA 缓存 ──────────────────────────────
    std::vector<uint8_t> bgraCache;
    uint8_t* lastBgra   = nullptr;
    int      lastStride = 0;
    bool     hasCached  = false;

    int64_t lastPts = AV_NOPTS_VALUE;
    auto interval   = Us(1000000 / 30);  // 33,333 us
    auto nextEncode = startClk;

    // Perf counters (per second)
    int newCapCnt = 0, capAttCnt = 0, encFrmCnt = 0;
    int64_t sumCapUs = 0, maxCapUs = 0;
    int64_t sumSwsUs = 0, maxSwsUs = 0;
    int64_t sumEncUs = 0, maxEncUs = 0;
    int64_t sumPushUs= 0, maxPushUs= 0;

    auto statsTime = startClk;

    printf("Streaming %dx%d → %dx%d... Ctrl+C to stop\n", srcW, srcH, encW, encH);
    SetConsoleCtrlHandler(onCtrl, TRUE);

    while (g_running) {
        auto now = Clock::now();

        // 30fps 调度
        if (now < nextEncode) {
            auto remainUs = std::chrono::duration_cast<Us>(nextEncode - now).count();
            if (remainUs > 2000) Sleep(1);
            else std::this_thread::yield();
            continue;
        }

        nextEncode += interval;
        if (now - nextEncode > Ms(100))
            nextEncode = now + interval;

        capAttCnt++;

        // 非阻塞采集
        auto t0 = Clock::now();
        uint8_t* bgra; int w, h, stride; int64_t ptsMs;
        bool newFrame = cap.getFrame(bgra, w, h, stride, ptsMs, 0);
        auto tCap = Clock::now();

        // cap timing: 每次 getFrame 都计入
        auto capUs = toUs(tCap, t0);
        sumCapUs += capUs; if (capUs > maxCapUs) maxCapUs = capUs;

        if (newFrame) {
            int sz = h * stride;
            if (bgraCache.size() < (size_t)sz) bgraCache.resize(sz);
            memcpy(bgraCache.data(), bgra, sz);
            lastBgra   = bgraCache.data();
            lastStride = stride;
            hasCached  = true;
            newCapCnt++;
        }

        // 编码（有缓存帧就执行）
        if (hasCached) {
            if (av_frame_make_writable(nv12) >= 0) {
                auto tPreSws = Clock::now();

                const uint8_t* srcData[4] = { lastBgra, nullptr, nullptr, nullptr };
                int srcLines[4] = { lastStride, 0, 0, 0 };
                sws_scale(sws, srcData, srcLines, 0, srcH,
                         nv12->data, nv12->linesize);
                auto tSws = Clock::now();
                auto swsUs = toUs(tSws, tPreSws);
                sumSwsUs += swsUs; if (swsUs > maxSwsUs) maxSwsUs = swsUs;

                int64_t elapsedUs = toUs(now, startClk);
                int64_t pts = av_rescale_q(elapsedUs, AVRational{1, 1000000}, venc.timeBase());
                if (lastPts != AV_NOPTS_VALUE && pts <= lastPts) pts = lastPts + 1;
                lastPts = pts;
                nv12->pts = pts;

                for (auto* pkt : venc.encode(nv12)) {
                    auto tEnc = Clock::now();
                    auto encUs = toUs(tEnc, tSws);
                    sumEncUs += encUs; if (encUs > maxEncUs) maxEncUs = encUs;

                    pusher.pushVideoPacket(pkt);
                    auto tPush = Clock::now();
                    auto pushUs = toUs(tPush, tEnc);
                    sumPushUs += pushUs; if (pushUs > maxPushUs) maxPushUs = pushUs;

                    av_packet_free(&pkt);
                }
                encFrmCnt++;
            }
        }

        // 每秒统计
        if (Clock::now() - statsTime >= Ms(1000)) {
            int reuse = encFrmCnt - newCapCnt;
            int vidMs = (int)av_rescale_q(lastPts, venc.timeBase(), AVRational{1, 1000});

            float avgCapMs  = capAttCnt > 0 ? (float)sumCapUs  / capAttCnt / 1000.0f : 0;
            float avgSwsMs  = encFrmCnt > 0 ? (float)sumSwsUs  / encFrmCnt / 1000.0f : 0;
            float avgEncMs  = encFrmCnt > 0 ? (float)sumEncUs  / encFrmCnt / 1000.0f : 0;
            float avgPushMs = encFrmCnt > 0 ? (float)sumPushUs / encFrmCnt / 1000.0f : 0;

            printf("[Perf] newCap=%d reuse=%d capAtt=%d encFps=%d cap=%.2f/%.2f ms sws=%.2f/%.2f ms enc=%.2f/%.2f ms push=%.2f/%.2f ms vidMs=%d\n",
                   newCapCnt, reuse, capAttCnt, encFrmCnt,
                   avgCapMs,  maxCapUs / 1000.0f,
                   avgSwsMs,  maxSwsUs / 1000.0f,
                   avgEncMs,  maxEncUs / 1000.0f,
                   avgPushMs, maxPushUs/ 1000.0f,
                   vidMs);

            newCapCnt = encFrmCnt = capAttCnt = 0;
            sumCapUs = sumSwsUs = sumEncUs = sumPushUs = 0;
            maxCapUs = maxSwsUs = maxEncUs = maxPushUs = 0;
            statsTime = Clock::now();
        }
    }

    // ── 6. 退出 ────────────────────────────────────
    printf("Flushing encoder...\n");
    for (auto* pkt : venc.drain()) { pusher.pushVideoPacket(pkt); av_packet_free(&pkt); }

    av_frame_free(&nv12);
    sws_freeContext(sws);
    pusher.close();
    venc.close();
    cap.close();
    timeEndPeriod(1);
    printf("=== Desktop Live Test: stopped ===\n");
    return 0;
}
