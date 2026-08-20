#include "LiveSession.h"
#include "Logger.h"
#include "SceneBuilder.h"
#include "IVideoRenderer.h"
#ifdef HAHA_ENABLE_D3D11_NATIVE
#include "D3D11Renderer.h"
#endif
#include "DesktopCaptureDXGI.h"
#include "CameraCapture.h"
#include "VideoEncoderH264.h"
#include "AudioCaptureWASAPI.h"
#include "AudioEncoderAAC.h"
#include "AudioPacketQueue.h"
#include "LivePusher.h"
#include <cstdio>
#include <cstring>
#include <mutex>
#include <chrono>
#include <windows.h>
#include <mmsystem.h>

using Clock     = std::chrono::steady_clock;
using TimePoint = Clock::time_point;
using Us        = std::chrono::microseconds;
using Ms        = std::chrono::milliseconds;

extern "C" {
#include <libavutil/mathematics.h>
}

static std::atomic_bool g_running{true};
static std::atomic_bool g_audioRunning{true};
static BOOL WINAPI onCtrl(DWORD) { g_running = false; g_audioRunning = false; return TRUE; }

// ── overlayNV12 ──────────────────────────────────
static bool overlayNV12(AVFrame* mainFrame, AVFrame* pipFrame,
                        int px, int py, int pw, int ph) {
    if (!mainFrame || !pipFrame) return false;
    if ((px|py|pw|ph) & 1) return false;
    if (px < 0 || py < 0 || px + pw > mainFrame->width || py + ph > mainFrame->height) return false;
    int mainS = mainFrame->linesize[0], pipS = pipFrame->linesize[0];
    int mainSUV = mainFrame->linesize[1], pipSUV = pipFrame->linesize[1];
    for (int y = 0; y < ph; y++)
        memcpy(mainFrame->data[0] + (py+y)*mainS + px, pipFrame->data[0] + y*pipS, pw);
    for (int y = 0; y < ph/2; y++)
        memcpy(mainFrame->data[1] + (py/2+y)*mainSUV + px, pipFrame->data[1] + y*pipSUV, pw);
    return true;
}

// ── LiveSession ──────────────────────────────────
LiveSession::LiveSession(const LiveConfig& cfg) : m_cfg(cfg) {}

LiveSession::~LiveSession() { stop(); }

bool LiveSession::start() {
    if (m_state == LiveState::Running) return false;
    // 重置全局停止标志（静态变量，上一轮 stop 后为 false）
    g_running = true;
    g_audioRunning = true;
    m_state = LiveState::Starting;
    m_scene = SceneBuilder::buildFromLiveConfig(m_cfg);
    m_pipRuntime = {m_cfg.pipX, m_cfg.pipY, m_cfg.pipW, m_cfg.pipH};
    timeBeginPeriod(1);
    Logger::info(LogCategory::LiveSession, "=== Desktop PIP AV Live Test (Phase 10B) ===\n");
    m_cfg.print();
    SetConsoleCtrlHandler(onCtrl, TRUE);

    if (!initDesktop())  { setError("DesktopCaptureDXGI open failed");  stop(); return false; }
    if (m_scene.hasCameraPip() && !initCamera()) { setError("CameraCapture_MF open failed"); stop(); return false; }
    if (!initEncoder())  { setError("VideoEncoderH264 open failed");    stop(); return false; }
    if (m_scene.hasMicrophone() && !initAudio())  { setError("AudioCaptureWASAPI open failed"); stop(); return false; }
    if (!initPusher())   { setError("LivePusher open failed");          stop(); return false; }

    m_state = LiveState::Running;
    Logger::info(LogCategory::LiveSession, "Streaming... Ctrl+C to stop\n");
    return true;
}

void LiveSession::setRuntimePipRect(int x, int y, int w, int h) {
    int ow = m_cfg.outW, oh = m_cfg.outH;
    if (w < 80) w = 80; if (h < 60) h = 60;
    if (w > ow) w = ow; if (h > oh) h = oh;
    if (x < 0) x = 0; if (y < 0) y = 0;
    if (x + w > ow) x = ow - w;
    if (y + h > oh) y = oh - h;
    x &= ~1; y &= ~1; w &= ~1; h &= ~1;
    std::lock_guard<std::mutex> lk(m_pipMutex);
    m_pipRuntime = {x, y, w, h};
}

LiveSession::PipRect LiveSession::getRuntimePipRect() {
    std::lock_guard<std::mutex> lk(m_pipMutex);
    return m_pipRuntime;
}

void LiveSession::setError(const char* msg) {
    m_lastError = msg;
    m_state = LiveState::Error;
    Logger::error(LogCategory::LiveSession, "LiveSession error: %s\n", msg);
}

void LiveSession::requestStop() {
    g_running = false;
}

bool LiveSession::setPipEnabled(bool enabled) {
    if (m_state != LiveState::Idle) {
        m_lastError = "Cannot change config after start()";
        return false;
    }
    m_cfg.enablePip = enabled;
    return true;
}

bool LiveSession::setMicEnabled(bool enabled) {
    if (m_state != LiveState::Idle) {
        m_lastError = "Cannot change config after start()";
        return false;
    }
    m_cfg.enableMic = enabled;
    return true;
}

bool LiveSession::updatePipRect(int x, int y, int w, int h) {
    if (m_state != LiveState::Idle) {
        m_lastError = "Cannot change config after start()";
        return false;
    }
    w &= ~1; h &= ~1; x &= ~1; y &= ~1;
    if (w <= 0 || h <= 0 || x < 0 || y < 0) {
        m_lastError = "Invalid pip rect: w/h must be >0, x/y must be >=0";
        return false;
    }
    if (x + w > m_cfg.outW || y + h > m_cfg.outH) {
        m_lastError = "Pip rect exceeds output bounds";
        return false;
    }
    m_cfg.pipW = w; m_cfg.pipH = h;
    m_cfg.pipX = x; m_cfg.pipY = y;
    return true;
}

bool LiveSession::initDesktop() {
    m_rt.desktop.cap = new DesktopCaptureDXGI();
    if (!m_rt.desktop.cap->open(0)) { Logger::error(LogCategory::Video, "DesktopCapture failed\n"); delete m_rt.desktop.cap; m_rt.desktop.cap = nullptr; return false; }
    m_rt.desktop.srcW = m_rt.desktop.cap->width(); m_rt.desktop.srcH = m_rt.desktop.cap->height();
    return true;
}

bool LiveSession::initCamera() {
    m_rt.camera.cam =new CameraCapture();
    if (!m_rt.camera.cam->open()) { Logger::error(LogCategory::Video, "Cam failed\n"); delete m_rt.camera.cam; m_rt.camera.cam =nullptr; return false; }
    m_rt.camera.camCache = new CameraSourceRuntime::CamCache();
    m_rt.camera.pipNv12 = av_frame_alloc();
    return true;
}

bool LiveSession::initEncoder() {
    m_venc = new VideoEncoderH264();
    if (!m_venc->open(m_cfg.outW, m_cfg.outH, m_cfg.fps, m_cfg.bitrate,
                      H264EncoderType::NVENC, AV_PIX_FMT_NV12, m_cfg.gop))
        { Logger::error(LogCategory::Video, "VEnc failed\n"); delete m_venc; m_venc = nullptr; return false; }

    m_rt.desktop.swsDesk = sws_getContext(m_rt.desktop.srcW, m_rt.desktop.srcH, AV_PIX_FMT_BGRA,
                               m_cfg.outW, m_cfg.outH, AV_PIX_FMT_NV12,
                               SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!m_rt.desktop.swsDesk) { Logger::error(LogCategory::Video, "swsDesk failed\n"); return false; }

    m_rt.desktop.mainNv12 = av_frame_alloc();
    m_rt.desktop.mainNv12->format = AV_PIX_FMT_NV12; m_rt.desktop.mainNv12->width = m_cfg.outW; m_rt.desktop.mainNv12->height = m_cfg.outH;
    if (av_frame_get_buffer(m_rt.desktop.mainNv12, 32) < 0) { Logger::error(LogCategory::Video, "mainNv12 buffer failed\n"); return false; }
    return true;
}

bool LiveSession::initAudio() {
    m_rt.audio.mic = new AudioCaptureWASAPI();
    if (!m_rt.audio.mic->open()) { Logger::error(LogCategory::Audio, "Mic failed\n"); delete m_rt.audio.mic; m_rt.audio.mic = nullptr; return false; }
    m_rt.audio.aenc = new AudioEncoderAAC();
    if (!m_rt.audio.aenc->open(m_rt.audio.mic->sampleRate(), m_rt.audio.mic->channels())) {
        Logger::error(LogCategory::Audio, "AAC failed\n"); delete m_rt.audio.aenc; m_rt.audio.aenc = nullptr; return false;
    }
    m_rt.audio.audioQueue = new AudioPacketQueue();
    m_rt.audio.audioBytesRead   = new std::atomic<int64_t>(0);
    m_rt.audio.audioPktsEncoded = new std::atomic<int64_t>(0);
    return true;
}

bool LiveSession::initPusher() {
    m_pusher = new LivePusher();
    const AVCodecContext* aCtx = (m_scene.hasMicrophone() && m_rt.audio.aenc) ? m_rt.audio.aenc->codecCtx() : nullptr;
    if (!m_pusher->open(m_cfg.url, m_venc->codecCtx(), aCtx)) {
        Logger::error(LogCategory::Pusher, "RTMP failed\n"); delete m_pusher; m_pusher = nullptr; return false;
    }
    return true;
}

// ── 线程 ─────────────────────────────────────────
void LiveSession::cameraLoop() {
    while (g_running) {
        uint8_t *y, *uv; int ys, uvs; int64_t ptsMs;
        if (m_rt.camera.cam->getFrame(y, uv, ys, uvs, ptsMs))
            m_rt.camera.camCache->update(y, ys, uv, uvs, m_rt.camera.cam->width(), m_rt.camera.cam->height());
        else
            Sleep(5);
    }
}

void LiveSession::audioLoop() {
    int bufSize = m_rt.audio.mic->maxPacketBytes() > 0 ? m_rt.audio.mic->maxPacketBytes() : 38400;
    std::vector<uint8_t> buf(bufSize);
    int statCnt = 0;
    while (g_audioRunning) {
        bool got = false;
        while (true) {
            int n = m_rt.audio.mic->readPCM(buf.data(), (int)buf.size());
            if (n == 0) break; if (n < 0) break;
            got = true;

            // 音频处理：noise gate → gain → limiter
            int nSamples = n / (int)sizeof(float);
            float* samples = reinterpret_cast<float*>(buf.data());

            // Mic muted: zero PCM to keep AAC stream continuous
            if (m_micMuted) {
                memset(buf.data(), 0, (size_t)n);
                // skip peak/rms update — keep last known values
            } else {
                float sumSq = 0, peak = 0;
                for (int i = 0; i < nSamples; i++) {
                    float s = samples[i];
                    float absS = (s < 0) ? -s : s;
                    if (absS > peak) peak = absS;
                    sumSq += s * s;
                }
                float rms = nSamples > 0 ? sqrtf(sumSq / nSamples) : 0;
                m_audioPeak = peak;
                m_audioRms  = rms;
            }

            float gate = m_noiseGate.load();
            float gain = m_micGain.load();

            // Soft knee noise gate:
            //   rms < gate*0.5  → silence (well below threshold)
            //   gate*0.5 ~ gate → smooth 0→1 ramp
            //   rms >= gate     → full gain, no attenuation
            if (!m_micMuted) {
                float rms = m_audioRms.load();
                if (rms < gate * 0.5f) {
                    gain = 0.0f;
                } else if (rms < gate) {
                    float t = (rms - gate * 0.5f) / (gate * 0.5f);
                    gain *= t;
                }
            }

            for (int i = 0; i < nSamples; i++) {
                float s = samples[i] * gain;
                if (s > 1.0f) s = 1.0f; else if (s < -1.0f) s = -1.0f;
                samples[i] = s;
            }

            // Periodic audio level log (~1 Hz)
            if (++statCnt % 50 == 1 && !m_micMuted) {
                Logger::info(LogCategory::Audio,
                    "audio level: peak=%.4f rms=%.4f gain=%.2f gate=%.4f\n",
                    m_audioPeak.load(), m_audioRms.load(), m_micGain.load(), m_noiseGate.load());
            }

            m_rt.audio.audioBytesRead->fetch_add(n, std::memory_order_relaxed);
            std::vector<AVPacket*> pkts;
            m_rt.audio.aenc->encodePCM(buf.data(), n, pkts);
            for (auto* p : pkts) {
                if (p->pts >= 0 && p->dts >= 0) {
                    m_rt.audio.audioQueue->push(p);
                    m_rt.audio.audioPktsEncoded->fetch_add(1, std::memory_order_relaxed);
                } else av_packet_free(&p);
            }
        }
        if (!got) Sleep(1);
    }
    std::vector<AVPacket*> flushPkts;
    m_rt.audio.aenc->flush(flushPkts);
    for (auto* p : flushPkts) {
        if (p->pts >= 0 && p->dts >= 0) m_rt.audio.audioQueue->push(p);
        else av_packet_free(&p);
    }
}

// ── 主循环 ───────────────────────────────────────
void LiveSession::run() {
    if (m_state != LiveState::Running) return;

    // 启动线程
    if (m_scene.hasCameraPip() && m_rt.camera.cam) m_rt.camera.camThread = std::thread(&LiveSession::cameraLoop, this);
    if (m_scene.hasMicrophone() && m_rt.audio.mic) m_rt.audio.audioThread = std::thread(&LiveSession::audioLoop, this);

    mainLoop();

    // 等待线程
    g_audioRunning = false;
    if (m_rt.camera.camThread.joinable())   m_rt.camera.camThread.join();
    if (m_rt.audio.audioThread.joinable()) m_rt.audio.audioThread.join();
    Logger::info(LogCategory::LiveSession, "Threads joined\n");

    // flush
    if (m_rt.audio.audioQueue && m_pusher) {
        AVPacket* apkt = nullptr;
        while (m_rt.audio.audioQueue->pop(apkt)) {
            m_pusher->pushAudioPacket(apkt);
            av_packet_free(&apkt);
        }
    }
    if (m_rt.audio.audioQueue) m_rt.audio.audioQueue->clear();
    if (m_venc) {
        for (auto* pkt : m_venc->drain()) {
            if (m_pusher) m_pusher->pushVideoPacket(pkt);
            av_packet_free(&pkt);
        }
    }
    if (m_rt.audio.audioQueue && m_pusher) {
        AVPacket* apkt = nullptr;
        while (m_rt.audio.audioQueue->pop(apkt)) {
            m_pusher->pushAudioPacket(apkt);
            av_packet_free(&apkt);
        }
    }
}

void LiveSession::mainLoop() {
    auto startClk     = Clock::now();
    auto interval     = Us(1000000 / m_cfg.fps);
    auto nextEncode   = startClk;
    auto statsTime    = startClk;
    int64_t lastVideoPts = AV_NOPTS_VALUE;

    int newDeskCnt = 0, encFrmCnt = 0, camUsedCnt = 0;
    int64_t statsLastAudPts = 0, statsAudWritten = 0;
    int64_t prevAudioBytes = 0, prevAudioPktsEnc = 0;
    auto drainAudioQueueLocal = [&]() {
        if (!m_scene.hasMicrophone() || !m_rt.audio.audioQueue || !m_pusher) return;
        AVPacket* apkt = nullptr;
        while (m_rt.audio.audioQueue->pop(apkt)) {
            // Silenced PCM already zeroed in audioLoop when mic muted — push normally
            m_pusher->pushAudioPacket(apkt);
            statsAudWritten++;
            statsLastAudPts = apkt->pts;
            av_packet_free(&apkt);
        }
    };

    while (g_running) {
        drainAudioQueueLocal();
        auto now = Clock::now();
        if (now < nextEncode) {
            auto rem = std::chrono::duration_cast<Us>(nextEncode - now).count();
            if (rem > 2000) Sleep(1); else std::this_thread::yield();
            drainAudioQueueLocal(); continue;
        }
        nextEncode += interval;
        if (now - nextEncode > Ms(100)) nextEncode = now + interval;

        // 桌面
        uint8_t* bgra; int w, h, stride; int64_t ptsMs;
        if (m_rt.desktop.cap->getFrame(bgra, w, h, stride, ptsMs, 0)) {
            int sz = h * stride;
            if (m_rt.desktop.bgraCache.size() < (size_t)sz) m_rt.desktop.bgraCache.resize(sz);
            memcpy(m_rt.desktop.bgraCache.data(), bgra, sz);
            m_rt.desktop.lastBgra = m_rt.desktop.bgraCache.data(); m_rt.desktop.lastStride = stride; m_rt.desktop.hasCached = true;
            newDeskCnt++;
        }
        if (!m_rt.desktop.hasCached) { drainAudioQueueLocal(); continue; }

        // 桌面 BGRA → mainNv12
        if (av_frame_make_writable(m_rt.desktop.mainNv12) < 0) { drainAudioQueueLocal(); continue; }
        {
            const uint8_t* s[4] = { m_rt.desktop.lastBgra, nullptr, nullptr, nullptr };
            int l[4] = { m_rt.desktop.lastStride, 0, 0, 0 };
            if (sws_scale(m_rt.desktop.swsDesk, s, l, 0, m_rt.desktop.srcH,
                         m_rt.desktop.mainNv12->data, m_rt.desktop.mainNv12->linesize) != m_cfg.outH)
                { drainAudioQueueLocal(); continue; }
        }

        // PIP
        if (m_scene.hasCameraPip() && m_rt.camera.pipNv12 && m_rt.camera.camCache) {
            auto pipRt = getRuntimePipRect();
            int cw, ch, cyS, cuvS;
            if (m_rt.camera.camCache->getLatest(m_rt.camera.camYOut, m_rt.camera.camUvOut, cw, ch, cyS, cuvS)) {
                if (!m_rt.camera.swsCamReady || cw != m_rt.camera.swsCamW || ch != m_rt.camera.swsCamH
                    || pipRt.w != m_rt.camera.pipNv12->width || pipRt.h != m_rt.camera.pipNv12->height) {
                    if (m_rt.camera.swsCam) sws_freeContext(m_rt.camera.swsCam);
                    m_rt.camera.swsCam = sws_getContext(cw, ch, AV_PIX_FMT_NV12,
                                              pipRt.w, pipRt.h, AV_PIX_FMT_NV12,
                                              SWS_BILINEAR, nullptr, nullptr, nullptr);
                    if (m_rt.camera.swsCam) { m_rt.camera.swsCamW = cw; m_rt.camera.swsCamH = ch; m_rt.camera.swsCamReady = true;
                        m_rt.camera.pipNv12->width = pipRt.w; m_rt.camera.pipNv12->height = pipRt.h;
                        av_frame_free(&m_rt.camera.pipNv12);
                        m_rt.camera.pipNv12 = av_frame_alloc();
                        m_rt.camera.pipNv12->format = AV_PIX_FMT_NV12;
                        m_rt.camera.pipNv12->width = pipRt.w; m_rt.camera.pipNv12->height = pipRt.h;
                        av_frame_get_buffer(m_rt.camera.pipNv12, 32);
                    }
                }
                if (m_rt.camera.swsCamReady) {
                    av_frame_make_writable(m_rt.camera.pipNv12);
                    const uint8_t* ps[2] = { m_rt.camera.camYOut.data(), m_rt.camera.camUvOut.data() };
                    int pl[2] = { cyS, cuvS };
                    if (sws_scale(m_rt.camera.swsCam, ps, pl, 0, ch,
                                 m_rt.camera.pipNv12->data, m_rt.camera.pipNv12->linesize) == pipRt.h) {
                        if (!m_pipMuted) {
                            overlayNV12(m_rt.desktop.mainNv12, m_rt.camera.pipNv12, pipRt.x, pipRt.y, pipRt.w, pipRt.h);
                        }
                        camUsedCnt++;
                    }
                }
            }
        }

        // 本地预览（不阻塞推流）
        auto* preview = m_previewRenderer.load();
        static int livePreviewDiagCount = 0;
        if (preview && m_rt.desktop.mainNv12 && m_rt.desktop.mainNv12->data[0]) {
            if (++livePreviewDiagCount <= 3) {
                Logger::info("LIVE_PREVIEW_SUBMIT count=%d renderer=%p w=%d h=%d ready=%d\n",
                    livePreviewDiagCount, static_cast<void*>(preview),
                    m_cfg.outW, m_cfg.outH,
#ifdef HAHA_ENABLE_D3D11_NATIVE
                    dynamic_cast<D3D11Renderer*>(preview)
                        ? (dynamic_cast<D3D11Renderer*>(preview)->isNativeRendererReady() ? 2 : 1) : 0
#else
                    0
#endif
                    );
            }
            int encW2 = m_cfg.outW, encH2 = m_cfg.outH;
            preview->updateFrameNV12(encW2, encH2,
                m_rt.desktop.mainNv12->data[0], m_rt.desktop.mainNv12->linesize[0],
                m_rt.desktop.mainNv12->data[1], m_rt.desktop.mainNv12->linesize[1]);
        } else if (!preview && ++livePreviewDiagCount <= 1) {
            Logger::warn("LIVE_PREVIEW_SKIPPED reason=no_renderer\n");
        }

        // PTS + encode
        int64_t elapsedUs = std::chrono::duration_cast<Us>(now - startClk).count();
        int64_t pts = av_rescale_q(elapsedUs, AVRational{1,1000000}, m_venc->timeBase());
        if (lastVideoPts != AV_NOPTS_VALUE && pts <= lastVideoPts) pts = lastVideoPts + 1;
        lastVideoPts = pts; m_rt.desktop.mainNv12->pts = pts;
        for (auto* pkt : m_venc->encode(m_rt.desktop.mainNv12)) {
            m_pusher->pushVideoPacket(pkt);
            av_packet_free(&pkt);
        }
        encFrmCnt++;
        drainAudioQueueLocal();

        // Stats
        if (Clock::now() - statsTime >= Ms(1000)) {
            int freshNow = 0;
            if (m_scene.hasCameraPip() && m_rt.camera.camCache) {
                std::lock_guard<std::mutex> lk(m_rt.camera.camCache->mtx);
                freshNow = m_rt.camera.camCache->freshCount; m_rt.camera.camCache->freshCount = 0;
            }
            int reuse = encFrmCnt - newDeskCnt;
            int vidMs = (int)av_rescale_q(lastVideoPts, m_venc->timeBase(), AVRational{1,1000});

            // 填 LiveStats
            m_stats.encFps    = encFrmCnt;
            m_stats.newDesk   = newDeskCnt;
            m_stats.reuseDesk = reuse;
            m_stats.videoMs   = vidMs;
            m_stats.outW = m_cfg.outW; m_stats.outH = m_cfg.outH;
            m_stats.pipEnabled = m_scene.hasCameraPip();
            m_stats.micEnabled = m_scene.hasMicrophone();
            if (m_scene.hasCameraPip()) {
                m_stats.camFps  = freshNow;
                m_stats.camUsed = camUsedCnt;
                m_stats.pipW = m_cfg.pipW; m_stats.pipH = m_cfg.pipH;
                m_stats.pipX = m_cfg.pipX; m_stats.pipY = m_cfg.pipY;
            }
            if (m_scene.hasMicrophone() && m_rt.audio.audioBytesRead && m_rt.audio.audioPktsEncoded && m_rt.audio.mic) {
                int64_t audBytesNow = m_rt.audio.audioBytesRead->load(std::memory_order_relaxed);
                int64_t audPktsEnc  = m_rt.audio.audioPktsEncoded->load(std::memory_order_relaxed);
                int64_t audBytesSec = audBytesNow - prevAudioBytes;
                int64_t audPktsSec  = audPktsEnc - prevAudioPktsEnc;
                prevAudioBytes = audBytesNow;
                prevAudioPktsEnc = audPktsEnc;
                m_stats.audioWr   = (int)audPktsSec;
                m_stats.audSamps  = audBytesSec / m_rt.audio.mic->frameSizeBytes();
                m_stats.avDiffMs  = (int)(av_rescale_q(statsLastAudPts,
                    AVRational{1, m_rt.audio.mic->sampleRate()}, AVRational{1,1000}) - vidMs);
                m_stats.queueSize = m_rt.audio.audioQueue->approxSize();
                m_stats.discCnt   = m_rt.audio.mic->resetDiscontinuityCount();
            }

            // 拼一行 Stats 后一次输出，保证 --no-stats 整行消失
            char buf[1024];
            int off = snprintf(buf, sizeof(buf),
                       "[PIPAV] newDesk=%d reuseDesk=%d encFps=%d",
                       m_stats.newDesk, m_stats.reuseDesk, m_stats.encFps);
            if (m_scene.hasCameraPip() && off < (int)sizeof(buf))
                off += snprintf(buf + off, sizeof(buf) - off,
                                " camFps=%d camUsed=%d", m_stats.camFps, m_stats.camUsed);
            if (m_scene.hasMicrophone() && off < (int)sizeof(buf))
                off += snprintf(buf + off, sizeof(buf) - off,
                                " audioWr=%d audSamps=%lld A-V=%d queue=%d disc=%d",
                                m_stats.audioWr, (long long)m_stats.audSamps,
                                m_stats.avDiffMs, m_stats.queueSize, m_stats.discCnt);
            if (off < (int)sizeof(buf))
                off += snprintf(buf + off, sizeof(buf) - off,
                                " out=%dx%d pip=%s", m_stats.outW, m_stats.outH,
                                m_stats.pipEnabled ? "on" : "off");
            if (m_scene.hasCameraPip() && off < (int)sizeof(buf))
                off += snprintf(buf + off, sizeof(buf) - off,
                                " %dx%d@(%d,%d)", m_stats.pipW, m_stats.pipH,
                                m_stats.pipX, m_stats.pipY);
            if (off < (int)sizeof(buf))
                off += snprintf(buf + off, sizeof(buf) - off,
                                " mic=%s vidMs=%d", m_stats.micEnabled ? "on" : "off",
                                m_stats.videoMs);
            Logger::stats("%s\n", buf);

            if (m_stats.queueSize > 200) Logger::warn("audioQueue too large: %d\n", m_stats.queueSize);

            newDeskCnt = encFrmCnt = camUsedCnt = statsAudWritten = 0;
            statsTime = Clock::now();
        }
    }
}

// ── 停止 ─────────────────────────────────────────
void LiveSession::stop() {
    if (m_state == LiveState::Stopped || m_stopped) return;
    m_state = LiveState::Stopping;
    m_stopped = true;

    if (m_rt.desktop.mainNv12) { av_frame_free(&m_rt.desktop.mainNv12); m_rt.desktop.mainNv12 = nullptr; }
    if (m_rt.camera.pipNv12)  { av_frame_free(&m_rt.camera.pipNv12);  m_rt.camera.pipNv12  = nullptr; }
    if (m_rt.camera.swsCam)   { sws_freeContext(m_rt.camera.swsCam);   m_rt.camera.swsCam   = nullptr; }
    if (m_rt.desktop.swsDesk)  { sws_freeContext(m_rt.desktop.swsDesk);  m_rt.desktop.swsDesk  = nullptr; }
    if (m_pusher)   { m_pusher->close(); delete m_pusher; m_pusher = nullptr; }
    if (m_rt.audio.aenc)     { m_rt.audio.aenc->close(); delete m_rt.audio.aenc; m_rt.audio.aenc = nullptr; }
    if (m_rt.audio.mic)      { m_rt.audio.mic->close();  delete m_rt.audio.mic;  m_rt.audio.mic  = nullptr; }
    if (m_venc)     { m_venc->close(); delete m_venc; m_venc = nullptr; }
    if (m_rt.camera.cam) { m_rt.camera.cam->close(); delete m_rt.camera.cam; m_rt.camera.cam = nullptr; }
    if (m_rt.desktop.cap)      { m_rt.desktop.cap->close();  delete m_rt.desktop.cap;  m_rt.desktop.cap  = nullptr; }
    if (m_rt.audio.audioQueue) { delete m_rt.audio.audioQueue; m_rt.audio.audioQueue = nullptr; }
    if (m_rt.camera.camCache)   { delete m_rt.camera.camCache;   m_rt.camera.camCache   = nullptr; }
    timeEndPeriod(1);
    m_state = LiveState::Stopped;
    Logger::info(LogCategory::LiveSession, "=== Desktop PIP AV Live Test: stopped ===\n");
}
