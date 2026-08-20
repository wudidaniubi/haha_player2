#pragma once
#include "SceneConfig.h"
#include <thread>
#include <atomic>
#include <mutex>
#include <vector>
#include <cstring>
#include <cstdint>

struct SwsContext;
struct AVFrame;

class DesktopCaptureDXGI;
class CameraCapture;
class VideoEncoderH264;
class AudioCaptureWASAPI;
class AudioEncoderAAC;
class AudioPacketQueue;

// ── Desktop source runtime ──────────────────────
struct DesktopSourceRuntime {
    bool enabled = true;
    Rect dstRect;
    DesktopCaptureDXGI* cap = nullptr;
    int srcW = 0, srcH = 0;
    SwsContext* swsDesk = nullptr;
    AVFrame*    mainNv12 = nullptr;
    std::vector<uint8_t> bgraCache;
    uint8_t* lastBgra = nullptr;
    int      lastStride = 0;
    bool     hasCached = false;
};

// ── Camera source runtime ───────────────────────
struct CameraSourceRuntime {
    bool enabled = false;
    Rect dstRect;
    CameraCapture* cam = nullptr;

    struct CamCache {
        std::mutex mtx;
        std::vector<uint8_t> yBuf, uvBuf;
        int width = 0, height = 0, yStride = 0, uvStride = 0;
        bool hasFrame = false;
        int freshCount = 0;

        void update(const uint8_t* y, int ys, const uint8_t* uv, int uvs, int w, int h) {
            std::lock_guard<std::mutex> lk(mtx);
            int ySize = ys * h, uvSize = uvs * h / 2;
            if (yBuf.size() < (size_t)ySize)   yBuf.resize(ySize);
            if (uvBuf.size() < (size_t)uvSize) uvBuf.resize(uvSize);
            memcpy(yBuf.data(), y, ySize);
            memcpy(uvBuf.data(), uv, uvSize);
            width = w; height = h; yStride = ys; uvStride = uvs;
            hasFrame = true; freshCount++;
        }
        bool getLatest(std::vector<uint8_t>& yOut, std::vector<uint8_t>& uvOut,
                       int& w, int& h, int& ys, int& uvs) {
            std::lock_guard<std::mutex> lk(mtx);
            if (!hasFrame) return false;
            int ySize = yStride * height, uvSize = uvStride * height / 2;
            if (yOut.size() < (size_t)ySize)   yOut.resize(ySize);
            if (uvOut.size() < (size_t)uvSize) uvOut.resize(uvSize);
            memcpy(yOut.data(), yBuf.data(), ySize);
            memcpy(uvOut.data(), uvBuf.data(), uvSize);
            w = width; h = height; ys = yStride; uvs = uvStride;
            return true;
        }
    };
    CamCache* camCache = nullptr;

    SwsContext* swsCam = nullptr;
    AVFrame*    pipNv12 = nullptr;
    std::thread camThread;

    int  swsCamW = 0, swsCamH = 0;
    bool swsCamReady = false;
    std::vector<uint8_t> camYOut, camUvOut;
};

// ── Audio source runtime ────────────────────────
struct AudioSourceRuntime {
    bool enabled = false;
    AudioCaptureWASAPI* mic  = nullptr;
    AudioEncoderAAC*    aenc = nullptr;
    AudioPacketQueue*   audioQueue = nullptr;
    std::thread         audioThread;
    std::atomic<int64_t>* audioBytesRead   = nullptr;
    std::atomic<int64_t>* audioPktsEncoded = nullptr;
};

// ── Scene runtime (non-copyable) ────────────────
struct SceneRuntime {
    DesktopSourceRuntime desktop;
    CameraSourceRuntime  camera;
    AudioSourceRuntime   audio;

    SceneRuntime() = default;
    SceneRuntime(const SceneRuntime&) = delete;
    SceneRuntime& operator=(const SceneRuntime&) = delete;
};
