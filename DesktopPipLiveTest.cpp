// Phase 6A: Desktop + Camera PIP → NV12 overlay → h264_nvenc → RTMP
// steady_clock 30fps + 非阻塞桌面采集 + BGRA 缓存 + 摄像头独立线程
#include "DesktopCaptureDXGI.h"
#include "CameraCapture.h"
#include "VideoEncoderH264.h"
#include "LivePusher.h"
#include <cstdio>
#include <cstring>
#include <vector>
#include <mutex>
#include <thread>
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

static volatile LONG g_running = 1;
static BOOL WINAPI onCtrl(DWORD) { g_running = 0; return TRUE; }

// ── 线程安全摄像头缓存 ────────────────────────────
struct CameraCache {
    std::mutex mtx;
    std::vector<uint8_t> yBuf, uvBuf;
    int width  = 0, height = 0;
    int yStride  = 0, uvStride = 0;
    bool hasFrame = false;
    int freshCount = 0;  // 本秒新帧计数（主线程 reset）

    void update(const uint8_t* y, int ys, const uint8_t* uv, int uvs, int w, int h) {
        std::lock_guard<std::mutex> lk(mtx);
        int ySize  = ys * h;
        int uvSize = uvs * h / 2;
        if (yBuf.size() < (size_t)ySize)   yBuf.resize(ySize);
        if (uvBuf.size() < (size_t)uvSize) uvBuf.resize(uvSize);
        memcpy(yBuf.data(), y, ySize);
        memcpy(uvBuf.data(), uv, uvSize);
        width  = w;   height = h;
        yStride = ys; uvStride = uvs;
        hasFrame = true;
        freshCount++;
    }

    bool getLatest(std::vector<uint8_t>& yOut, std::vector<uint8_t>& uvOut,
                   int& w, int& h, int& ys, int& uvs) {
        std::lock_guard<std::mutex> lk(mtx);
        if (!hasFrame) return false;
        int ySize  = yStride * height;
        int uvSize = uvStride * height / 2;
        if (yOut.size() < (size_t)ySize)   yOut.resize(ySize);
        if (uvOut.size() < (size_t)uvSize) uvOut.resize(uvSize);
        memcpy(yOut.data(),  yBuf.data(),  ySize);
        memcpy(uvOut.data(), uvBuf.data(), uvSize);
        w = width; h = height;
        ys = yStride; uvs = uvStride;
        return true;
    }
};

// ── NV12 PIP 叠加 ─────────────────────────────────
static bool overlayNV12(AVFrame* mainFrame, AVFrame* pipFrame,
                        int px, int py, int pw, int ph)
{
    if (!mainFrame || !pipFrame) return false;
    if ((px|py|pw|ph) & 1) return false;
    int mainW = mainFrame->width, mainH = mainFrame->height;
    if (px < 0 || py < 0 || px + pw > mainW || py + ph > mainH) return false;

    // Y 平面
    int mainStride = mainFrame->linesize[0];
    int pipStride  = pipFrame->linesize[0];
    for (int y = 0; y < ph; y++)
        memcpy(mainFrame->data[0] + (py + y) * mainStride + px,
               pipFrame->data[0]  + y * pipStride, pw);

    // UV 平面（高 ÷ 2）
    int mainStrideUV = mainFrame->linesize[1];
    int pipStrideUV  = pipFrame->linesize[1];
    int pxUV = px, pyUV = py / 2;
    for (int y = 0; y < ph / 2; y++)
        memcpy(mainFrame->data[1] + (pyUV + y) * mainStrideUV + pxUV,
               pipFrame->data[1]  + y * pipStrideUV, pw);

    return true;
}

int main()
{
    timeBeginPeriod(1);
    setvbuf(stdout, nullptr, _IONBF, 0);
    printf("=== Desktop PIP Live Test ===\n");

    // ── 1. 桌面采集 ──────────────────────────────
    DesktopCaptureDXGI cap;
    if (!cap.open(0)) { printf("DesktopCapture failed\n"); timeEndPeriod(1); return 1; }
    int srcW = cap.width(), srcH = cap.height();

    // ── 2. 摄像头采集 ────────────────────────────
    CameraCapture cam;
    if (!cam.open()) { printf("Cam failed\n"); cap.close(); timeEndPeriod(1); return 1; }
    int camW = cam.width(), camH = cam.height();

    // ── 3. 编码器 (1280x800, 4Mbps, GOP=15) ──────
    int encW = 1280, encH = 800;
    VideoEncoderH264 venc;
    if (!venc.open(encW, encH, 30, 4000000, H264EncoderType::NVENC,
                   AV_PIX_FMT_NV12, 15))
        { printf("VEnc failed\n"); cam.close(); cap.close(); timeEndPeriod(1); return 1; }

    // ── 4. 推流 ────────────────────────────────────
    LivePusher pusher;
    if (!pusher.open("rtmp://localhost/live/test", venc.codecCtx(), nullptr))
        { printf("RTMP failed\n"); venc.close(); cam.close(); cap.close(); timeEndPeriod(1); return 1; }

    auto startClk = Clock::now();

    // ── 5. swsDesk: BGRA → NV12 1280×800 ──────────
    SwsContext* swsDesk = sws_getContext(srcW, srcH, AV_PIX_FMT_BGRA,
                                         encW, encH, AV_PIX_FMT_NV12,
                                         SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!swsDesk) { printf("swsDesk failed\n"); pusher.close(); venc.close(); cam.close(); cap.close(); timeEndPeriod(1); return 1; }

    AVFrame* mainNv12 = av_frame_alloc();
    if (!mainNv12) { sws_freeContext(swsDesk); pusher.close(); venc.close(); cam.close(); cap.close(); timeEndPeriod(1); return 1; }
    mainNv12->format = AV_PIX_FMT_NV12; mainNv12->width = encW; mainNv12->height = encH;
    if (av_frame_get_buffer(mainNv12, 32) < 0) {
        av_frame_free(&mainNv12); sws_freeContext(swsDesk);
        pusher.close(); venc.close(); cam.close(); cap.close(); timeEndPeriod(1); return 1;
    }

    // ── 6. PIP 参数 ──────────────────────────────
    int pipW = 320, pipH = 180;
    int pipX = encW - pipW - 20;  // 940 (偶数)
    int pipY = encH - pipH - 20;  // 600 (偶数)
    printf("DesktopPIP: src=%dx%d cam=%dx%d out=%dx%d pip=%dx%d @(%d,%d)\n",
           srcW, srcH, camW, camH, encW, encH, pipW, pipH, pipX, pipY);

    // ── 7. 摄像头缓存 + 线程 ──────────────────────
    CameraCache camCache;

    std::thread camThread([&]() {
        while (g_running) {
            uint8_t *y, *uv; int ys, uvs; int64_t ptsMs;
            if (cam.getFrame(y, uv, ys, uvs, ptsMs))
                camCache.update(y, ys, uv, uvs, cam.width(), cam.height());
            else
                Sleep(5);
        }
    });

    // ── 8. swsCam（延迟创建，用第一帧真实尺寸）───
    SwsContext* swsCam   = nullptr;
    AVFrame*    pipNv12  = av_frame_alloc();
    bool        swsCamReady = false;
    int         swsCamW = 0, swsCamH = 0;

    // ── 9. BGRA 缓存 ─────────────────────────────
    std::vector<uint8_t> bgraCache;
    uint8_t* lastBgra   = nullptr;
    int      lastStride = 0;
    bool     hasCached  = false;

    std::vector<uint8_t> camYOut, camUvOut;

    int64_t lastVideoPts = AV_NOPTS_VALUE;
    auto interval   = Us(1000000 / 30);
    auto nextEncode = startClk;
    auto statsTime  = startClk;

    int newDeskCnt = 0, reuseDesk = 0, encFrmCnt = 0;
    int camFps = 0, camUsedCnt = 0, lastFresh = 0;

    printf("Streaming desktop + PIP cam... Ctrl+C to stop\n");
    SetConsoleCtrlHandler(onCtrl, TRUE);

    while (g_running) {
        auto now = Clock::now();
        if (now < nextEncode) {
            auto remainUs = std::chrono::duration_cast<Us>(nextEncode - now).count();
            if (remainUs > 2000) Sleep(1);
            else std::this_thread::yield();
            continue;
        }
        nextEncode += interval;
        if (now - nextEncode > Ms(100)) nextEncode = now + interval;

        // 桌面采集
        uint8_t* bgra; int w, h, stride; int64_t ptsMs;
        if (cap.getFrame(bgra, w, h, stride, ptsMs, 0)) {
            int sz = h * stride;
            if (bgraCache.size() < (size_t)sz) bgraCache.resize(sz);
            memcpy(bgraCache.data(), bgra, sz);
            lastBgra   = bgraCache.data();
            lastStride = stride;
            hasCached  = true;
            newDeskCnt++;
        }

        if (!hasCached) continue;

        // 桌面 BGRA → mainNv12
        if (av_frame_make_writable(mainNv12) < 0) continue;
        {
            const uint8_t* s[4] = { lastBgra, nullptr, nullptr, nullptr };
            int l[4] = { lastStride, 0, 0, 0 };
            if (sws_scale(swsDesk, s, l, 0, srcH,
                         mainNv12->data, mainNv12->linesize) != encH) continue;
        }

        // 摄像头 PIP
        int cw, ch, cyStride, cuvStride;
        if (camCache.getLatest(camYOut, camUvOut, cw, ch, cyStride, cuvStride)) {
            // 延迟创建 / 尺寸变化重建 swsCam
            if (!swsCamReady || cw != swsCamW || ch != swsCamH) {
                if (swsCam) sws_freeContext(swsCam);
                swsCam = sws_getContext(cw, ch, AV_PIX_FMT_NV12,
                                        pipW, pipH, AV_PIX_FMT_NV12,
                                        SWS_BILINEAR, nullptr, nullptr, nullptr);
                if (swsCam) {
                    swsCamW = cw; swsCamH = ch; swsCamReady = true;
                    if (pipNv12->data[0] == nullptr) {
                        pipNv12->format = AV_PIX_FMT_NV12;
                        pipNv12->width  = pipW;
                        pipNv12->height = pipH;
                        av_frame_get_buffer(pipNv12, 32);
                    }
                }
            }

            if (swsCamReady) {
                av_frame_make_writable(pipNv12);
                const uint8_t* ps[2] = { camYOut.data(), camUvOut.data() };
                int pl[2] = { cyStride, cuvStride };
                if (sws_scale(swsCam, ps, pl, 0, ch,
                             pipNv12->data, pipNv12->linesize) == pipH) {
                    overlayNV12(mainNv12, pipNv12, pipX, pipY, pipW, pipH);
                    camUsedCnt++;
                }
            }
        }

        // PTS + 编码 + 推流
        int64_t elapsedUs = std::chrono::duration_cast<Us>(now - startClk).count();
        int64_t pts = av_rescale_q(elapsedUs, AVRational{1,1000000}, venc.timeBase());
        if (lastVideoPts != AV_NOPTS_VALUE && pts <= lastVideoPts) pts = lastVideoPts + 1;
        lastVideoPts = pts;
        mainNv12->pts = pts;

        for (auto* pkt : venc.encode(mainNv12)) {
            pusher.pushVideoPacket(pkt);
            av_packet_free(&pkt);
        }
        encFrmCnt++;

        // 每秒统计
        if (Clock::now() - statsTime >= Ms(1000)) {
            int freshNow = 0;
            {
                std::lock_guard<std::mutex> lk(camCache.mtx);
                freshNow = camCache.freshCount;
                camCache.freshCount = 0;
            }
            int reuse = encFrmCnt - newDeskCnt;
            int vidMs = (int)av_rescale_q(lastVideoPts, venc.timeBase(), AVRational{1,1000});

            printf("[PIP] newDesk=%d reuseDesk=%d camFps=%d encFps=%d camUsed=%d out=%dx%d pip=%dx%d vidMs=%d\n",
                   newDeskCnt, reuse, freshNow, encFrmCnt, camUsedCnt,
                   encW, encH, pipW, pipH, vidMs);

            newDeskCnt = encFrmCnt = camUsedCnt = 0;
            statsTime = Clock::now();
        }
    }

    // ── 10. 退出 ──────────────────────────────────
    printf("Stopping...\n");
    if (camThread.joinable()) camThread.join();
    printf("Cam thread joined\n");

    for (auto* pkt : venc.drain()) { pusher.pushVideoPacket(pkt); av_packet_free(&pkt); }

    if (swsCam) sws_freeContext(swsCam);
    av_frame_free(&pipNv12);
    av_frame_free(&mainNv12);
    sws_freeContext(swsDesk);
    pusher.close();
    venc.close();
    cam.close();
    cap.close();
    timeEndPeriod(1);
    printf("=== Desktop PIP Live Test: stopped ===\n");
    return 0;
}
