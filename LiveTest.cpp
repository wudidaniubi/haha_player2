// ── 架构说明 ──────────────────────────────────────────
// 视频 PTS：wall clock (GetTickCount64)，转 venc.timeBase {1,30}，单调保护
// 音频 PTS：sample count (m_pts += 1024)，timeBase {1,48000}
// 音频线程：独立 readPCM → encodePCM → push to AudioPacketQueue
// 主线程：  视频采集/编码/推流 + drain audioQueue → pushAudioPacket
// LivePusher 只在主线程写包，避免 av_interleaved_write_frame 多线程并发
//
// Camera NV12 + WASAPI Mic (独立线程) → h264_nvenc + AAC → LivePusher → RTMP
#include "LivePusher.h"
#include "CameraCapture.h"
#include "VideoEncoderH264.h"
#include "AudioCaptureWASAPI.h"
#include "AudioEncoderAAC.h"
#include "AudioPacketQueue.h"
#include <cstdio>
#include <cstring>
#include <vector>
#include <thread>
#include <atomic>
#include <windows.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
}

static std::atomic_bool g_running{true};
static std::atomic_bool g_audioRunning{true};
static BOOL WINAPI onCtrl(DWORD) { g_running = false; g_audioRunning = false; return TRUE; }

static bool copyNV12ToFrame(AVFrame* frame,
                            const uint8_t* yData,
                            const uint8_t* uvData,
                            int yStride,
                            int uvStride,
                            int w,
                            int h)
{
    if (!frame || !yData || !uvData) return false;
    if (yStride < w || uvStride < w) return false;
    if (av_frame_make_writable(frame) < 0) return false;

    for (int i = 0; i < h; i++)
        memcpy(frame->data[0] + i * frame->linesize[0],
               yData + i * yStride, w);
    for (int i = 0; i < h / 2; i++)
        memcpy(frame->data[1] + i * frame->linesize[1],
               uvData + i * uvStride, w);
    return true;
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    printf("=== Live Streaming: Camera + Mic (audio thread) ===\n");

    // ── 1. 视频 ──────────────────────────────────
    CameraCapture cam;
    if (!cam.open()) { printf("Cam failed\n"); return 1; }
    int w = cam.width(), h = cam.height();

    VideoEncoderH264 venc;
    if (!venc.open(w, h, 30, 2000000, H264EncoderType::NVENC, AV_PIX_FMT_NV12))
        { printf("VEnc failed\n"); return 1; }

    // ── 2. 音频 ──────────────────────────────────
    AudioCaptureWASAPI mic;
    if (!mic.open()) { printf("Mic failed\n"); cam.close(); return 1; }

    AudioEncoderAAC aenc;
    if (!aenc.open(mic.sampleRate(), mic.channels())) {
        mic.close(); cam.close(); return 1;
    }

    // ── 3. 推流 ──────────────────────────────────
    LivePusher pusher;
    if (!pusher.open("rtmp://localhost/live/test",
                     venc.codecCtx(), aenc.codecCtx()))
        { printf("RTMP failed\n"); aenc.close(); mic.close(); cam.close(); return 1; }

    // 统一起始时间（wall clock），在主循环 + 音频线程之前
    int64_t startMs = GetTickCount64();

    // ── 4. NV12 AVFrame ──────────────────────────
    AVFrame* nv12 = av_frame_alloc();
    nv12->format = AV_PIX_FMT_NV12;
    nv12->width = w; nv12->height = h;
    av_frame_get_buffer(nv12, 32);

    // ── 5. 音频队列 + 线程 ───────────────────────
    AudioPacketQueue audioQueue;

    // 跨线程统计（audio 线程写，主线程读 + reset）
    std::atomic<int64_t> audioBytesRead{0};
    std::atomic<int64_t> audioPktsEncoded{0};

    int audioBufSize = mic.maxPacketBytes() > 0 ? mic.maxPacketBytes() : 38400;
    printf("LiveTest: audioBuf=%d bytes, maxPacketBytes=%d\n",
           audioBufSize, mic.maxPacketBytes());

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
                        audioQueue.push(p);  // 队列接管所有权
                        audioPktsEncoded.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        av_packet_free(&p);
                    }
                }
            }
            if (!gotData) Sleep(1);
        }

        // flush 编码器
        std::vector<AVPacket*> flushPkts;
        aenc.flush(flushPkts);
        for (auto* p : flushPkts) {
            if (p->pts >= 0 && p->dts >= 0) {
                audioQueue.push(p);
            } else {
                av_packet_free(&p);
            }
        }
    });

    printf("Streaming %dx%d + %dHz %dch... Ctrl+C to stop\n",
           w, h, mic.sampleRate(), mic.channels());
    SetConsoleCtrlHandler(onCtrl, TRUE);

    // ── 6. 主循环 ─────────────────────────────────
    int64_t statsVidPkts = 0, statsAudWritten = 0;
    int64_t statsLastVidPts = 0, statsLastAudPts = 0;
    DWORD   statsTick = GetTickCount64();
    int64_t prevAudioBytes = 0, prevAudioPktsEncoded = 0;
    int64_t lastVideoPts = AV_NOPTS_VALUE;  // 单调递增保护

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
        // drain 队列（视频前）
        drainAudioQueue();

        // 视频：采集 → 编码 → 推流
        uint8_t *y, *uv; int ys, uvs; int64_t camPts;
        if (cam.getFrame(y, uv, ys, uvs, camPts)) {
            if (copyNV12ToFrame(nv12, y, uv, ys, uvs, w, h)) {
                // 视频 PTS = wall clock elapsed, 转编码器 time_base {1,30}
                int64_t elapsedMs = (int64_t)(GetTickCount64() - startMs);
                int64_t vidPts = av_rescale_q(elapsedMs,
                                              AVRational{1, 1000},
                                              venc.timeBase());
                // 单调保护：避免 wall clock 舍入导致重复/倒退
                if (lastVideoPts != AV_NOPTS_VALUE && vidPts <= lastVideoPts)
                    vidPts = lastVideoPts + 1;
                lastVideoPts = vidPts;
                nv12->pts = vidPts;

                for (auto* pkt : venc.encode(nv12)) {
                    pusher.pushVideoPacket(pkt);
                    statsVidPkts++;
                    statsLastVidPts = pkt->pts;
                    av_packet_free(&pkt);
                }
            }
        } else {
            Sleep(2);
        }

        // drain 队列（视频后）
        drainAudioQueue();

        // 每秒统计
        DWORD now = GetTickCount64();
        if (now - statsTick >= 1000) {
            int64_t audBytesNow = audioBytesRead.load(std::memory_order_relaxed);
            int64_t audPktsEnc  = audioPktsEncoded.load(std::memory_order_relaxed);

            int64_t audBytesThisSec = audBytesNow - prevAudioBytes;
            int64_t audPktsThisSec  = audPktsEnc - prevAudioPktsEncoded;
            prevAudioBytes = audBytesNow;
            prevAudioPktsEncoded = audPktsEnc;

            double audSamples = (double)audBytesThisSec / mic.frameSizeBytes();
            int vidMs = (int)av_rescale_q(statsLastVidPts,
                                          venc.timeBase(), AVRational{1, 1000});
            int audMs = (int)av_rescale_q(statsLastAudPts,
                                          AVRational{1, mic.sampleRate()}, AVRational{1, 1000});
            int qSize = audioQueue.approxSize();
            int discCnt = mic.resetDiscontinuityCount();

            printf("[Stats] video=%lld/s audioEnc=%lld/s audioWr=%lld/s audBytes=%lld audSamps=%.0f vidMs=%d audMs=%d A-V=%dms queue=%d disc=%d\n",
                   (long long)statsVidPkts,
                   (long long)audPktsThisSec,
                   (long long)statsAudWritten,
                   (long long)audBytesThisSec,
                   audSamples,
                   vidMs, audMs,
                   (int)((int64_t)audMs - (int64_t)vidMs),
                   qSize, discCnt);

            if (qSize > 200) {
                printf("WARN: audioQueue too large: %d\n", qSize);
            }

            statsVidPkts = 0;
            statsAudWritten = 0;
            statsTick = now;
        }
    }

    // ── 7. 退出 ────────────────────────────────────
    printf("Stopping...\n");
    g_audioRunning = false;
    if (audioThread.joinable()) audioThread.join();
    printf("Audio thread joined\n");

    // drain 剩余音频
    drainAudioQueue();
    audioQueue.clear();

    // flush 视频
    for (auto* pkt : venc.drain()) {
        pusher.pushVideoPacket(pkt);
        av_packet_free(&pkt);
    }

    // 最终 drain
    drainAudioQueue();

    pusher.close();
    aenc.close();
    mic.close();
    venc.close();
    cam.close();

    av_frame_free(&nv12);
    printf("=== Live Streaming: stopped ===\n");
    return 0;
}
