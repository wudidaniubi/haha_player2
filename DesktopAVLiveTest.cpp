// Phase 5C-Latency: Desktop 1280x800 + Mic → h264_nvenc + AAC → RTMP
// 视频: steady_clock 30fps 调度 + wall clock PTS + BGRA 缓存复用
// 音频: 独立线程 + AudioPacketQueue + sample count PTS
#include "DesktopCaptureDXGI.h"
#include "VideoEncoderH264.h"
#include "AudioCaptureWASAPI.h"
#include "AudioEncoderAAC.h"
#include "AudioPacketQueue.h"
#include "LivePusher.h"
#include <cstdio>
#include <cstring>
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>
#include <windows.h>

extern "C" {
#include <libswscale/swscale.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
}

#pragma comment(lib, "winmm.lib")

using Clock     = std::chrono::steady_clock;
using TimePoint = Clock::time_point;
using Us        = std::chrono::microseconds;
using Ms        = std::chrono::milliseconds;

static std::atomic_bool g_running{true};
static std::atomic_bool g_audioRunning{true};
static BOOL WINAPI onCtrl(DWORD) { g_running = false; g_audioRunning = false; return TRUE; }

static inline int64_t toUs(TimePoint t, TimePoint start) {
    return std::chrono::duration_cast<Us>(t - start).count();
}

int main()
{
    timeBeginPeriod(1);
    setvbuf(stdout, nullptr, _IONBF, 0);
    printf("=== Desktop AV Live Test (Low Latency) ===\n");

    // ── 1. 桌面采集 ──────────────────────────────
    DesktopCaptureDXGI cap;
    if (!cap.open(0)) { printf("DesktopCapture failed\n"); timeEndPeriod(1); return 1; }
    int srcW = cap.width(), srcH = cap.height();
    int encW = 1280, encH = 800;
    printf("DesktopAV: src=%dx%d enc=%dx%d\n", srcW, srcH, encW, encH);

    // ── 2. 视频编码器 (1280x800, 4Mbps, GOP=15) ──
    VideoEncoderH264 venc;
    if (!venc.open(encW, encH, 30, 4000000, H264EncoderType::NVENC,
                   AV_PIX_FMT_NV12, 15))
        { printf("VEnc failed\n"); cap.close(); timeEndPeriod(1); return 1; }

    // ── 3. 音频 ────────────────────────────────────
    AudioCaptureWASAPI mic;
    if (!mic.open()) { printf("Mic failed\n"); venc.close(); cap.close(); timeEndPeriod(1); return 1; }

    AudioEncoderAAC aenc;
    if (!aenc.open(mic.sampleRate(), mic.channels())) {
        mic.close(); venc.close(); cap.close(); timeEndPeriod(1); return 1;
    }

    // ── 4. 推流 (双 codec) ───────────────────────
    LivePusher pusher;
    if (!pusher.open("rtmp://localhost/live/test", venc.codecCtx(), aenc.codecCtx()))
        { printf("RTMP failed\n"); aenc.close(); mic.close(); venc.close(); cap.close(); timeEndPeriod(1); return 1; }

    auto startClk = Clock::now();

    // ── 5. sws_scale: BGRA → NV12 ────────────────
    SwsContext* sws = sws_getContext(srcW, srcH, AV_PIX_FMT_BGRA,
                                     encW, encH, AV_PIX_FMT_NV12,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) { pusher.close(); aenc.close(); mic.close(); venc.close(); cap.close(); timeEndPeriod(1); return 1; }

    AVFrame* nv12 = av_frame_alloc();
    if (!nv12) { sws_freeContext(sws); pusher.close(); aenc.close(); mic.close(); venc.close(); cap.close(); timeEndPeriod(1); return 1; }
    nv12->format = AV_PIX_FMT_NV12; nv12->width = encW; nv12->height = encH;
    if (av_frame_get_buffer(nv12, 32) < 0) {
        av_frame_free(&nv12); sws_freeContext(sws);
        pusher.close(); aenc.close(); mic.close(); venc.close(); cap.close(); timeEndPeriod(1); return 1;
    }

    // ── 6. 音频线程 ──────────────────────────────
    AudioPacketQueue audioQueue;
    std::atomic<int64_t> audioBytesRead{0};
    std::atomic<int64_t> audioPktsEncoded{0};
    int audioBufSize = mic.maxPacketBytes() > 0 ? mic.maxPacketBytes() : 38400;

    std::thread audioThread([&]() {
        std::vector<uint8_t> buf(audioBufSize);
        while (g_audioRunning) {
            bool gotData = false;
            while (true) {
                int n = mic.readPCM(buf.data(), (int)buf.size());
                if (n == 0) break;
                if (n < 0) break;
                gotData = true;
                audioBytesRead.fetch_add(n, std::memory_order_relaxed);
                std::vector<AVPacket*> pkts;
                aenc.encodePCM(buf.data(), n, pkts);
                for (auto* p : pkts) {
                    if (p->pts >= 0 && p->dts >= 0) {
                        audioQueue.push(p);
                        audioPktsEncoded.fetch_add(1, std::memory_order_relaxed);
                    } else av_packet_free(&p);
                }
            }
            if (!gotData) Sleep(1);
        }
        std::vector<AVPacket*> flushPkts;
        aenc.flush(flushPkts);
        for (auto* p : flushPkts) {
            if (p->pts >= 0 && p->dts >= 0) audioQueue.push(p);
            else av_packet_free(&p);
        }
    });

    // ── 7. 主循环 ─────────────────────────────────
    printf("Streaming desktop %dx%d + %dHz %dch... Ctrl+C to stop\n",
           srcW, srcH, mic.sampleRate(), mic.channels());
    SetConsoleCtrlHandler(onCtrl, TRUE);

    // BGRA 缓存
    std::vector<uint8_t> bgraCache;
    uint8_t* lastBgra   = nullptr;
    int      lastStride = 0;
    bool     hasCached  = false;

    int64_t lastVideoPts = AV_NOPTS_VALUE;
    int64_t statsLastAudPts = 0;
    int64_t prevAudioBytes = 0, prevAudioPktsEnc = 0;
    int64_t statsAudWritten = 0;

    // Perf 计数
    int newCapCnt = 0, capAttCnt = 0, encFrmCnt = 0;

    auto interval   = Us(1000000 / 30);
    auto nextEncode = startClk;
    auto statsTime  = startClk;

    auto drainAudioQueue = [&]() {
        AVPacket* apkt = nullptr;
        while (audioQueue.pop(apkt)) {
            pusher.pushAudioPacket(apkt);
            statsAudWritten++;
            statsLastAudPts = apkt->pts;
            av_packet_free(&apkt);
        }
    };

    while (g_running) {
        drainAudioQueue();

        auto now = Clock::now();

        // 30fps 调度
        if (now < nextEncode) {
            auto remainUs = std::chrono::duration_cast<Us>(nextEncode - now).count();
            if (remainUs > 2000) Sleep(1);
            else std::this_thread::yield();
            drainAudioQueue();
            continue;
        }

        nextEncode += interval;
        if (now - nextEncode > Ms(100))
            nextEncode = now + interval;

        capAttCnt++;

        // 非阻塞采集
        uint8_t* bgra; int w, h, stride; int64_t ptsMs;
        bool newFrame = cap.getFrame(bgra, w, h, stride, ptsMs, 0);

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
        if (hasCached && av_frame_make_writable(nv12) >= 0) {
            const uint8_t* srcData[4] = { lastBgra, nullptr, nullptr, nullptr };
            int srcLines[4] = { lastStride, 0, 0, 0 };
            if (sws_scale(sws, srcData, srcLines, 0, srcH,
                         nv12->data, nv12->linesize) == encH) {
                int64_t elapsedUs = toUs(now, startClk);
                int64_t pts = av_rescale_q(elapsedUs, AVRational{1,1000000}, venc.timeBase());
                if (lastVideoPts != AV_NOPTS_VALUE && pts <= lastVideoPts) pts = lastVideoPts + 1;
                lastVideoPts = pts;
                nv12->pts = pts;

                for (auto* pkt : venc.encode(nv12)) {
                    pusher.pushVideoPacket(pkt);
                    av_packet_free(&pkt);
                }
                encFrmCnt++;
            }
        }

        drainAudioQueue();

        // 每秒统计
        if (Clock::now() - statsTime >= Ms(1000)) {
            int64_t audBytesNow = audioBytesRead.load(std::memory_order_relaxed);
            int64_t audPktsEnc  = audioPktsEncoded.load(std::memory_order_relaxed);
            int64_t audBytesThisSec = audBytesNow - prevAudioBytes;
            int64_t audPktsThisSec  = audPktsEnc - prevAudioPktsEnc;
            prevAudioBytes = audBytesNow;
            prevAudioPktsEnc = audPktsEnc;

            int reuse = encFrmCnt - newCapCnt;
            double audSamps = (double)audBytesThisSec / mic.frameSizeBytes();
            int vidMs = (int)av_rescale_q(lastVideoPts, venc.timeBase(), AVRational{1,1000});
            int audMs = (int)av_rescale_q(statsLastAudPts,
                                          AVRational{1, mic.sampleRate()}, AVRational{1,1000});
            int qSize   = audioQueue.approxSize();
            int discCnt = mic.resetDiscontinuityCount();

            printf("[DesktopAV] newCap=%d reuse=%d encFps=%d audioEnc=%lld audioWr=%lld audSamps=%.0f vidMs=%d audMs=%d A-V=%d queue=%d disc=%d\n",
                   newCapCnt, reuse, encFrmCnt,
                   (long long)audPktsThisSec, (long long)statsAudWritten,
                   audSamps, vidMs, audMs,
                   (int)((int64_t)audMs - (int64_t)vidMs),
                   qSize, discCnt);

            if (qSize > 200) printf("WARN: audioQueue too large: %d\n", qSize);

            newCapCnt = encFrmCnt = capAttCnt = 0;
            statsAudWritten = 0;
            statsTime = Clock::now();
        }
    }

    // ── 8. 退出 ────────────────────────────────────
    printf("Stopping...\n");
    g_audioRunning = false;
    if (audioThread.joinable()) audioThread.join();
    printf("Audio thread joined\n");

    drainAudioQueue();
    audioQueue.clear();

    for (auto* pkt : venc.drain()) { pusher.pushVideoPacket(pkt); av_packet_free(&pkt); }
    drainAudioQueue();

    av_frame_free(&nv12);
    sws_freeContext(sws);
    pusher.close();
    aenc.close();
    mic.close();
    venc.close();
    cap.close();
    timeEndPeriod(1);
    printf("=== Desktop AV Live Test: stopped ===\n");
    return 0;
}
