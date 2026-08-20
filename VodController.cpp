#include "VodController.h"
#include "VideoRenderItem.h"
#include "VodHDRHelper.h"
#include "PlayerCore.h"
#include "QtAudioOutput.h"
#ifdef HAHA_ENABLE_D3D11_NATIVE
#include "D3D11DeviceOwner.h"
#include "D3D11Renderer.h"
#include <libavutil/hwcontext_d3d11va.h>
#endif
#include "Logger.h"
#include <QAudioFormat>
#include <QAudioDevice>
#include <QMediaDevices>
#include <QCoreApplication>
#include <QTimer>
#include <cmath>
#include <cassert>
#include <chrono>
#include <cstdarg>
#include <windows.h>

#include <windows.h>

Q_LOGGING_CATEGORY(lcVod, "media.vod")

static_assert(sizeof(soundtouch::SAMPLETYPE) == sizeof(int16_t),
    "SoundTouch SAMPLETYPE must be int16_t");

VodController::VodController(QObject *parent)
    : QObject(parent), m_apiClient(new VodApiClient(this)),
      m_audioManager(new AudioManager(this)),
      m_soundTouch(std::make_unique<soundtouch::SoundTouch>()),
    m_core(std::make_unique<PlayerCore>())
{
    connect(m_apiClient, &VodApiClient::videoListReady,  this, &VodController::videoListReady);
    connect(m_apiClient, &VodApiClient::categoriesReady, this, &VodController::categoriesReady);
    connect(m_apiClient, &VodApiClient::fetchFailed,     this, &VodController::fetchFailed);
    connect(m_audioManager, &AudioManager::tracksReady,  this, &VodController::audioTracksReady);

    PlayerCallbacks cbs;
    cbs.onPausedChanged = [this](bool paused) {
        QMetaObject::invokeMethod(this, [this, paused] {
            emit pausedStateChanged(paused);
        }, Qt::QueuedConnection);
    };
    cbs.onEndedChanged = [this](bool ended) {
        QMetaObject::invokeMethod(this, [this, ended] {
            emit pausedStateChanged(ended);
        }, Qt::QueuedConnection);
    };
    cbs.onOpenResult = [this](OpenResult r) {
        QMetaObject::invokeMethod(this, [this, r = std::move(r)]() mutable {
            handleOpenResult(std::move(r));
        }, Qt::QueuedConnection);
    };
    m_core->setCallbacks(std::move(cbs));
}

VodController::~VodController()
{
    Logger::info(LogCategory::Vod, "VOD_DTOR_BEGIN\n");
    stopPlayVod();
    delete m_audioOutput; m_audioOutput = nullptr;
    // Architecture invariant: stopPlayVod joined all threads
    assert(!m_videoDecodeThread.joinable());
    assert(!m_audioDecodeThread.joinable());
    assert(!m_videoRenderThread.joinable());
    assert(!m_audioTrackSwitchThread.joinable());
    Logger::info(LogCategory::Vod, "VOD_DTOR_END\n");
}

// =========================================================================
// fetchVideoUrl / fetchCategories 已迁移至 VodApiClient
// =========================================================================

// decodeInterruptCallback → PlayerCore::openInterruptCallback

void VodController::suspendPlay()
{
    if (!m_core->isSessionActive()) return;
    qCDebug(lcVod) << "⏸️ [伪销毁] 启动秒级挂起，屏蔽界面感知...";
    if (!m_core->requestPause()) return;
    m_renderItem = nullptr;
    if (m_audioOutput) m_audioOutput->pause();
    qCDebug(lcVod) << "✅ [挂起成功] 画面与声音已切断，UI 线程瞬间放行！";
}

// ── Centralized abort+join protocol ─────────────────────────
// Must be called only after requestStop() accepted and stoppedSid is valid.
// Order: abort flags → abort all queues → stop audio sink → join all threads.
void VodController::requestAbortAndJoinWorkers(uint64_t stoppedSid)
{
    m_core->requestDemuxStop(stoppedSid);
    m_core->abortPlaybackQueues(stoppedSid);

    // Stop audio I/O but keep AudioPlayDevice alive until track-switch thread is joined
    Logger::info(LogCategory::Vod, "AUDIO_SINK_STOP_BEGIN\n");
    if (m_audioOutput) m_audioOutput->stop();
    Logger::info(LogCategory::Vod, "AUDIO_SINK_STOP_END\n");

    // Join track-switch thread first (may be joining m_audioDecodeThread internally)
    Logger::info(LogCategory::Vod, "AUDIO_TRACK_SWITCH_JOIN_BEGIN\n");
    if (m_audioTrackSwitchThread.joinable()) m_audioTrackSwitchThread.join();
    Logger::info(LogCategory::Vod, "AUDIO_TRACK_SWITCH_JOIN_END\n");

    // Join Demux (inner joinDemux logs BEGIN/END with sid)
    m_core->joinDemux(stoppedSid);

    // Join all playback threads — move out of member first to avoid lock contention
    {
        std::thread decodeThread = std::move(m_videoDecodeThread);
        Logger::info(LogCategory::Vod, "VIDEO_DECODE_JOIN_BEGIN joinable=%d\n",
            decodeThread.joinable() ? 1 : 0);
        if (decodeThread.joinable()) decodeThread.join();
        Logger::info(LogCategory::Vod, "VIDEO_DECODE_JOIN_END\n");
    }
    {
        std::thread audioThread = std::move(m_audioDecodeThread);
        Logger::info(LogCategory::Vod, "AUDIO_DECODE_JOIN_BEGIN\n");
        if (audioThread.joinable()) audioThread.join();
        Logger::info(LogCategory::Vod, "AUDIO_DECODE_JOIN_END\n");
    }
    {
        std::thread renderThread = std::move(m_videoRenderThread);
        Logger::info(LogCategory::Vod, "VIDEO_RENDER_JOIN_BEGIN\n");
        if (renderThread.joinable()) renderThread.join();
        Logger::info(LogCategory::Vod, "VIDEO_RENDER_JOIN_END\n");
    }

    // Now safe to destroy AudioPlayDevice (no thread references it)
    if (m_audioOutput) m_audioOutput->close();

    // Bind pending renderer that was deferred during active session
    if (m_pendingRenderItem) {
        Logger::info(LogCategory::Video, "RENDER_ITEM_REBIND_AFTER_STOP\n");
        auto* item = m_pendingRenderItem;
        m_pendingRenderItem = nullptr;
        setRenderItem(item);
    }
}

void VodController::stopPlayVod()
{
    StopResult r = m_core->requestStop();
    if (!r.accepted) {
        Logger::info(LogCategory::Vod, "[VOD] stop ignored\n");
        return;
    }
    Logger::info(LogCategory::Vod, "[VOD] stop requested prevState=%d\n", (int)r.previousState);

    if (r.previousState == PlayerState::Opening) {
        // Abort already set by requestStop → OpenInterruptContext
        Logger::info(LogCategory::Vod, "[VOD] stop during opening, abort sent\n");
        return;
    }

    if (!m_borrowedFormatCtx) {
        m_core->markStopped();
        Logger::info(LogCategory::Vod, "[VOD] stop ignored (nothing to stop)\n");
        return;
    }

    m_playbackAbortRequested = true;
    m_audioClipping.store(false, std::memory_order_relaxed);

    requestAbortAndJoinWorkers(r.stoppedSessionId);

    // ── Phase 4: Non-queue cleanup (all threads joined, safe) ──
    m_soundTouch->clear();
    m_speedPercent.store(100, std::memory_order_relaxed);

    // ── Phase 5: Clear queues (no consumers active) ──
    m_core->clearStoppedPlaybackQueues(r.stoppedSessionId);

    // ── Phase 6: Synchronous codec cleanup (all threads joined — safe) ──
    if (m_videoCodecCtx) {
        avcodec_flush_buffers(m_videoCodecCtx);
        avcodec_free_context(&m_videoCodecCtx);
    }
    if (m_audioCodecCtx) {
        avcodec_flush_buffers(m_audioCodecCtx);
        avcodec_free_context(&m_audioCodecCtx);
    }
    if (m_swrCtx) {
        swr_free(&m_swrCtx);
        m_swrCtx = nullptr;
    }
    m_borrowedFormatCtx = nullptr;

    m_core->finishActiveStop(r.stoppedSessionId);
    Logger::info(LogCategory::Vod, "[VOD] cleanup finished\n");
}

void VodController::onPlaybackEOF(uint64_t eofSid)
{
    // Emit final position BEFORE marking ended — so QML renders it before state transition
    auto clockSnap = m_audioOutput ? m_audioOutput->playbackClock() : AudioClockSnapshot{};
    if (clockSnap.valid) {
        int finalSec = (int)(clockSnap.mediaPtsUs / 1'000'000);
        emit positionChanged(finalSec);
        m_lastReportedSecond = finalSec;
    }

    if (!m_core->markPlaybackEnded(eofSid)) return;
    // markPlaybackEnded triggers onEndedChanged → QML

    bool pauseChanged = m_core->requestPause();
    // requestPause triggers onPausedChanged → QML
    if (pauseChanged && m_audioOutput) m_audioOutput->pause();
}

void VodController::startPlayVod(const QString& url)
{
    m_playbackAbortRequested = true;
    if (m_core->isSessionActive() && !m_core->isOpening()) {
        stopPlayVod();
    }

    m_playbackAbortRequested = false;
    m_core->clearStoppedPlaybackQueues(m_core->currentSession());
    m_audioClipping.store(false, std::memory_order_relaxed);
    m_clipTargetSeconds.store(0.0, std::memory_order_relaxed);

    uint64_t gen = m_core->beginOpen();
    if (gen == 0) {
        Logger::info(LogCategory::Vod, "[VOD] play blocked state=%d\n", (int)m_core->state());
        return;
    }

    Logger::info(LogCategory::Vod, "[VOD] play requested url=%s session=%llu\n",
        qPrintable(url), (unsigned long long)gen);

    m_core->preparePlaybackQueues(gen);

    OpenRequest req; req.url = url.toStdString(); req.timeoutUs = 5000000;
    if (!m_core->startOpen(gen, req)) {
        Logger::error(LogCategory::Vod, "[VOD] startOpen failed session=%llu\n", (unsigned long long)gen);
        return;
    }
}

bool VodController::finishStartPlayVod()
{
    if (m_playbackAbortRequested || !m_borrowedFormatCtx) return false;

    if (m_borrowedFormatCtx->duration != AV_NOPTS_VALUE) {
        emit durationReady(m_borrowedFormatCtx->duration / AV_TIME_BASE);
    }

    m_videoStreamIdx = -1;
    m_audioManager->scanTracks(m_borrowedFormatCtx);
    m_audioStreamIdx = m_audioManager->streamIndex();
    Logger::info(LogCategory::Audio, "AUDIO_DIAG: audioStreamIdx=%d videoStreamIdx=%d nb_streams=%u\n",
        m_audioStreamIdx, m_videoStreamIdx, m_borrowedFormatCtx->nb_streams);
    for (unsigned int i = 0; i < m_borrowedFormatCtx->nb_streams; i++) {
        AVStream* st = m_borrowedFormatCtx->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            m_videoStreamIdx = i;
            m_videoTimeBase = av_q2d(st->time_base);
            break;
        }
    }
    if (m_audioStreamIdx != -1)
        m_audioTimeBase = av_q2d(m_borrowedFormatCtx->streams[m_audioStreamIdx]->time_base);

    if (m_videoStreamIdx != -1) {
        AVCodecParameters* videoPar = m_borrowedFormatCtx->streams[m_videoStreamIdx]->codecpar;
        const AVCodec* videoCodec = nullptr;
        bool hwOk = false;
        AVBufferRef* hwDev = nullptr;

        if (videoPar->codec_id == AV_CODEC_ID_AV1) {
            m_isAV1 = true;
            videoCodec = avcodec_find_decoder_by_name("libdav1d");
            if (!videoCodec) videoCodec = avcodec_find_decoder(videoPar->codec_id);
            qCDebug(lcVod) << "【AV1软解】libdav1d";
        } else {
            videoCodec = avcodec_find_decoder(videoPar->codec_id);
            // Reset session-level shared state for new play
            resetD3D11SharedSessionState();
            // 1. D3D11VA 优先（尝试共享设备 → 失败则退回到自动创建）
#ifdef HAHA_ENABLE_D3D11_NATIVE
            if (!hwOk) {
                auto owner = ensureD3D11DeviceOwner();
                if (owner) {
                    hwDev = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
                    if (hwDev) {
                        auto* baseCtx = reinterpret_cast<AVHWDeviceContext*>(hwDev->data);
                        auto* d3dCtx  = reinterpret_cast<AVD3D11VADeviceContext*>(baseCtx->hwctx);
                        ID3D11Device* dev = owner->device.Get();
                        dev->AddRef();  // FFmpeg takes ownership of this reference
                        d3dCtx->device = dev;
                        d3dCtx->BindFlags |= D3D11_BIND_SHADER_RESOURCE;
                        if (av_hwdevice_ctx_init(hwDev) >= 0) {
                            hwOk = true; m_useD3D11VA = true;
                            Logger::info(LogCategory::Video,
                                "D3D11_FFMPEG_DEVICE_READY actualDevice=%p shared=1\n",
                                static_cast<void*>(dev));
                        } else {
                            Logger::error(LogCategory::Video,
                                "D3D11_FFMPEG_SHARED_FAILED stage=hwdevice_ctx_init\n");
                            av_buffer_unref(&hwDev); hwDev = nullptr;
                            m_d3d11SharedStatus.ffmpegSharedReady = false;
                        }
                    } else {
                        Logger::error(LogCategory::Video,
                            "D3D11_FFMPEG_SHARED_FAILED stage=hwdevice_ctx_alloc\n");
                    }
                }
            }
#endif
            // 1b. D3D11VA 自动创建回退（共享设备失败时的降级路径）
            if (!hwOk && av_hwdevice_ctx_create(&hwDev, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) >= 0) {
                hwOk = true; m_useD3D11VA = true;
#ifdef HAHA_ENABLE_D3D11_NATIVE
                m_d3d11SharedStatus.ffmpegSharedReady = false;
                m_d3d11SharedStatus.sameDevice = false;
#endif
                Logger::info(LogCategory::Video,
                    "VIDEO_HWDEC_FALLBACK backend=legacy_d3d11va\n");
            }
            // 2. CUVID 回退
            if (!hwOk && av_hwdevice_ctx_create(&hwDev, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0) >= 0) {
                const char* hwName = nullptr;
                if (videoPar->codec_id == AV_CODEC_ID_HEVC)      hwName = "hevc_cuvid";
                else if (videoPar->codec_id == AV_CODEC_ID_H264) hwName = "h264_cuvid";
                else if (videoPar->codec_id == AV_CODEC_ID_VP9)  hwName = "vp9_cuvid";
                if (hwName) {
                    const AVCodec* hwCodec = avcodec_find_decoder_by_name(hwName);
                    if (hwCodec) { videoCodec = hwCodec; hwOk = true; qCDebug(lcVod) << "【GPU硬解】" << hwName; }
                }
            }
        }

        m_videoCodecCtx = avcodec_alloc_context3(videoCodec);
        avcodec_parameters_to_context(m_videoCodecCtx, videoPar);
        m_videoCodecCtx->thread_count = hwOk ? 1 : (m_isAV1 ? 0 : 4);
        if (hwOk) m_videoCodecCtx->hw_device_ctx = av_buffer_ref(hwDev);
        avcodec_open2(m_videoCodecCtx, videoCodec, nullptr);
        if (hwDev) av_buffer_unref(&hwDev);
#ifdef HAHA_ENABLE_D3D11_NATIVE
        refreshD3D11SharedDeviceStatus();
#endif

        // ── ZC-2.1: D3D11 zero-copy config check (native renderer pending ZC-3) ──
        {
            static const bool zcRequested = []() -> bool {
                const char* v = std::getenv("VOD_D3D11_ZERO_COPY");
                return v && std::atoi(v) > 0;
            }();
            const bool sharedReady = m_d3d11SharedStatus.ownerReady &&
                                     m_d3d11SharedStatus.ffmpegSharedReady &&
                                     m_d3d11SharedStatus.rendererBound &&
                                     m_d3d11SharedStatus.sameDevice;
            bool nativeRendererReady = false;
            {
                auto* d3d11 = dynamic_cast<D3D11Renderer*>(m_renderItem);
                nativeRendererReady = d3d11 && d3d11->isNativeRendererReady();
            }
            const bool zcAvailable = sharedReady && nativeRendererReady &&
                                     m_d3d11SharedStatus.multithreadProtected;
            const bool zcEffective = zcRequested && zcAvailable;
            const char* reason = !zcRequested ? "request_disabled" :
                !m_d3d11SharedStatus.ownerReady ? "device_owner_failed" :
                !m_d3d11SharedStatus.ffmpegSharedReady ? "ffmpeg_not_shared" :
                !m_d3d11SharedStatus.rendererBound ? "renderer_not_bound" :
                !m_d3d11SharedStatus.sameDevice ? "device_mismatch" :
                !m_d3d11SharedStatus.multithreadProtected ? "multithread_not_protected" :
                !nativeRendererReady ? "native_renderer_not_ready" :
                "enabled";
            Logger::info(LogCategory::Video,
                "D3D11_ZERO_COPY_CONFIG requested=%d sharedDevice=%d nativeRenderer=%d "
                "available=%d reason=%s effective=%d",
                (int)zcRequested, (int)sharedReady, (int)nativeRendererReady,
                (int)zcAvailable, reason, (int)zcEffective);

            // Session-level zero-copy state machine
            if (!zcRequested) {
                m_zeroCopyState.store(ZeroCopyState::Disabled, std::memory_order_release);
            } else if (!sharedReady || !nativeRendererReady) {
                m_zeroCopyState.store(ZeroCopyState::Failed, std::memory_order_release);
                Logger::info(LogCategory::Video,
                    "D3D11_ZERO_COPY_SESSION_STATE state=failed reason=%s fallback=cpu\n",
                    zcAvailable ? "enabled" : reason);
            } else {
                m_zeroCopyState.store(ZeroCopyState::Probing, std::memory_order_release);
                Logger::info(LogCategory::Video,
                    "D3D11_ZERO_COPY_SESSION_STATE state=probing\n");
            }
        }

        // ── Decoder diagnostics ──
        {
            const char* codecName = videoCodec ? videoCodec->name : "null";
            const char* hwName = "none";
            if (m_useD3D11VA) hwName = "d3d11va";
            else if (hwOk) hwName = "cuda/cuvid";
            Logger::info(LogCategory::Video,
                "VIDEO_DECODER_INIT codec=%s w=%d h=%d pixFmt=%d profile=%d level=%d "
                "hw=%s threads=%d",
                codecName,
                m_videoCodecCtx->width, m_videoCodecCtx->height,
                m_videoCodecCtx->pix_fmt,
                m_videoCodecCtx->profile, m_videoCodecCtx->level,
                hwName, m_videoCodecCtx->thread_count);
        }

        HDRParams hdr = detectHDR(m_videoCodecCtx, videoPar, m_borrowedFormatCtx, m_videoStreamIdx);
        m_isHdr = hdr.isHdr;
        if (m_renderItem) {
            m_renderItem->setColorMatrix(hdr.shaderMat.data());
            m_renderItem->setBrightness(hdr.bright, hdr.contrast);
            if (m_isHdr) m_renderItem->setMaxCLL(hdr.maxCLL);
        }
    }

    if (m_audioStreamIdx != -1) {
        AVCodecParameters* audioPar = m_borrowedFormatCtx->streams[m_audioStreamIdx]->codecpar;
        const AVCodec* audioCodec = avcodec_find_decoder(audioPar->codec_id);
        Logger::info(LogCategory::Audio, "AUDIO_DIAG: codec=%s sampleRate=%d channels=%d fmt=%d\n",
            audioCodec ? audioCodec->name : "null",
            audioPar->sample_rate, audioPar->ch_layout.nb_channels, audioPar->format);
        m_audioCodecCtx = avcodec_alloc_context3(audioCodec);
        avcodec_parameters_to_context(m_audioCodecCtx, audioPar);
        m_audioCodecCtx->thread_count = 1;
        avcodec_open2(m_audioCodecCtx, audioCodec, nullptr);

        av_channel_layout_default(&m_outChannelLayout, 2);
        swr_alloc_set_opts2(&m_swrCtx, &m_outChannelLayout, m_outSampleFmt, m_outSampleRate, &m_audioCodecCtx->ch_layout, m_audioCodecCtx->sample_fmt, m_audioCodecCtx->sample_rate, 0, nullptr);
        swr_init(m_swrCtx);

        m_soundTouch->setChannels(2);
        m_soundTouch->setSampleRate(m_outSampleRate);
        m_soundTouch->setSetting(SETTING_USE_QUICKSEEK, 0);
        m_soundTouch->setSetting(SETTING_SEQUENCE_MS, 20);
        m_soundTouch->setSetting(SETTING_SEEKWINDOW_MS, 12);
        m_soundTouch->setSetting(SETTING_OVERLAP_MS, 8);
        m_soundTouch->setTempo(m_speedPercent.load(std::memory_order_relaxed) / 100.0);

        QAudioFormat format;
        format.setSampleRate(m_outSampleRate);
        format.setChannelConfig(QAudioFormat::ChannelConfigStereo);
        format.setSampleFormat(QAudioFormat::Int16);

        const SessionId outputSessionId = m_core->currentSession();
        if (!m_audioOutput) m_audioOutput = new QtAudioOutput();
        AudioFormat afmt; afmt.sampleRate = m_outSampleRate; afmt.channelCount = 2; afmt.sampleSize = 2;
        m_audioOutput->open(afmt);
        m_audioOutput->setVolume(m_volume);
        m_audioOutput->start(&m_core->audioPcmQueue(), m_audioTimeBase,
            outputSessionId,
            [this]() { return m_core->currentSeekGeneration(); });
        Logger::info(LogCategory::Audio,
            "AUDIO_DIAG: QtAudioOutput started state=%d err=%d sampleRate=%d device=%s",
            (int)m_audioOutput->state(), m_audioOutput->error(),
            m_outSampleRate,
            qPrintable(QMediaDevices::defaultAudioOutput().description()));
    } else {
        Logger::info(LogCategory::Audio, "AUDIO_DIAG: no audio stream found, skipping audio init\n");
    }

    // m_isPlaying migrated → m_core->completeOpen() sets Active
    // m_isSeeking migrated → PlayerCore::seekTransitionActive resets in beginOpen()
    // m_isPaused reset handled by PlayerCore::beginOpen()

    return true;
}

#ifdef HAHA_ENABLE_D3D11_NATIVE
std::shared_ptr<D3D11DeviceOwner> VodController::ensureD3D11DeviceOwner()
{
    if (!m_d3d11DeviceOwner) {
        m_d3d11DeviceOwner = D3D11DeviceOwner::create();
        if (m_d3d11DeviceOwner) {
            m_d3d11SharedStatus.ownerReady = true;
            m_d3d11SharedStatus.multithreadProtected = m_d3d11DeviceOwner->multithreadProtected;
            // Dual-entry: if renderer already attached, bind it now
            tryPrepareD3D11Renderer();
        }
    }
    return m_d3d11DeviceOwner;
}

void VodController::resetD3D11SharedSessionState()
{
    m_d3d11SharedStatus.ffmpegSharedReady = false;
    m_d3d11SharedStatus.sameDevice = false;
    m_playbackThreadsStarted = false;
    m_threadsStartedSid = 0;
    m_rendererReadyRetryPending = false;
}

void VodController::refreshD3D11SharedDeviceStatus()
{
    if (!m_d3d11DeviceOwner) return;

    // FFmpeg actual device
    ID3D11Device* ffmpegDevice = nullptr;
    if (m_videoCodecCtx && m_videoCodecCtx->hw_device_ctx) {
        auto* hwBase = reinterpret_cast<AVHWDeviceContext*>(
            m_videoCodecCtx->hw_device_ctx->data);
        if (hwBase && hwBase->type == AV_HWDEVICE_TYPE_D3D11VA) {
            auto* d3dCtx = reinterpret_cast<AVD3D11VADeviceContext*>(hwBase->hwctx);
            ffmpegDevice = d3dCtx ? d3dCtx->device : nullptr;
        }
    }

    // Renderer actual device
    ID3D11Device* rendererDevice = nullptr;
    auto* d3d11 = dynamic_cast<D3D11Renderer*>(m_renderItem);
    if (d3d11) {
        rendererDevice = d3d11->nativeDeviceForDiagnostics();
    }

    m_d3d11SharedStatus.ffmpegSharedReady = (ffmpegDevice != nullptr &&
        ffmpegDevice == m_d3d11DeviceOwner->device.Get());
    // rendererBound is NOT set here — only by actual setSharedDevice return value
    m_d3d11SharedStatus.rendererInitialized = (rendererDevice != nullptr);
    m_d3d11SharedStatus.sameDevice = (ffmpegDevice != nullptr &&
        rendererDevice != nullptr && ffmpegDevice == rendererDevice);

    Logger::info(LogCategory::Video,
        "D3D11_DEVICE_SHARED_STATUS "
        "owner=%d ffmpegShared=%d rendererBound=%d rendererInit=%d "
        "ffmpegDevice=%p rendererDevice=%p same=%d multithreadProtected=%d",
        (int)m_d3d11SharedStatus.ownerReady,
        (int)m_d3d11SharedStatus.ffmpegSharedReady,
        (int)m_d3d11SharedStatus.rendererBound,
        (int)m_d3d11SharedStatus.rendererInitialized,
        static_cast<void*>(ffmpegDevice),
        static_cast<void*>(rendererDevice),
        (int)m_d3d11SharedStatus.sameDevice,
        (int)m_d3d11SharedStatus.multithreadProtected);
}

bool VodController::isD3D11SharedRendererReady() const
{
    if (!m_d3d11DeviceOwner) return false;
    auto* d3d11 = dynamic_cast<D3D11Renderer*>(m_renderItem);
    if (!d3d11) return false;
    ID3D11Device* rdev = d3d11->nativeDeviceForDiagnostics();
    ID3D11Device* sdev = d3d11->sharedDeviceForDiagnostics();
    ID3D11Device* odev = m_d3d11DeviceOwner->device.Get();
    return rdev != nullptr && odev != nullptr && rdev == odev && sdev == odev &&
           m_d3d11SharedStatus.ffmpegSharedReady &&
           m_d3d11SharedStatus.sameDevice;
}

bool VodController::tryPrepareD3D11Renderer()
{
    auto* d3d11 = dynamic_cast<D3D11Renderer*>(m_renderItem);
    if (!d3d11) {
        m_d3d11SharedStatus.rendererBound = false;
        m_d3d11SharedStatus.rendererInitialized = false;
        return false;
    }

    auto owner = ensureD3D11DeviceOwner();
    if (!owner || !owner->device || !owner->context) return false;

    d3d11->setDevicePolicy(D3D11DevicePolicy::ExternalRequired);
    bool bound = d3d11->setSharedDevice(owner);
    m_d3d11SharedStatus.rendererBound =
        bound && (d3d11->sharedDeviceForDiagnostics() == owner->device.Get());

    if (!m_d3d11SharedStatus.rendererBound) {
        refreshD3D11SharedDeviceStatus();
        return false;
    }

    if (!d3d11->nativeDeviceForDiagnostics()) {
        d3d11->initializeD3D11();
    }
    m_d3d11SharedStatus.rendererInitialized =
        (d3d11->nativeDeviceForDiagnostics() != nullptr);

    refreshD3D11SharedDeviceStatus();
    return isD3D11SharedRendererReady();
}

void VodController::waitForRendererAndStart(uint64_t sid)
{
    m_rendererReadyRetryPending = false;

    if (sid != m_core->currentSession()) {
        Logger::info(LogCategory::Video,
            "PLAY_OPEN_WAIT_CANCELLED sid=%llu reason=stale_session\n",
            (unsigned long long)sid);
        return;
    }

    if (tryPrepareD3D11Renderer()) {
        Logger::info(LogCategory::Video,
            "PLAY_OPEN_RENDERER_READY sid=%llu renderer=%p device=%p\n",
            (unsigned long long)sid,
            static_cast<void*>(m_renderItem),
            m_d3d11DeviceOwner
                ? static_cast<void*>(m_d3d11DeviceOwner->device.Get()) : nullptr);
        startPlaybackThreadsOnce(sid);
        return;
    }

    if (m_playbackThreadsStarted) return;

    const int64_t nowUs = diagSteadyNowUs();
    if (m_rendererWaitStartedUs == 0) m_rendererWaitStartedUs = nowUs;
    if (++m_rendererWaitAttempts > 250 || nowUs - m_rendererWaitStartedUs > kRendererWaitTimeoutUs) {
        Logger::error(LogCategory::Video,
            "PLAY_OPEN_FAILED reason=renderer_init_timeout sid=%llu waitMs=%lld attempts=%d\n",
            (unsigned long long)sid,
            (long long)((nowUs - m_rendererWaitStartedUs) / 1000),
            m_rendererWaitAttempts);
        m_rendererWaitStartedUs = 0; m_rendererWaitAttempts = 0;
        cleanupPreparedResources(); m_borrowedFormatCtx = nullptr;
        m_core->finishStoppedOpen(sid); return;
    }

    m_rendererReadyRetryPending = true;
    QTimer::singleShot(20, this, [this, sid] { waitForRendererAndStart(sid); });
}

void VodController::startPlaybackThreadsOnce(uint64_t sid)
{
    // Marker only — actual thread start happens in handleOpenResult
    // after the barrier is satisfied.  This is called when the renderer
    // becomes ready; the next handleOpenResult call will pass the barrier.
    (void)sid;
}
#endif

void VodController::setRenderItem(QQuickItem* item)
{
    auto* newRenderer = dynamic_cast<IVideoRenderer*>(item);
#ifdef HAHA_ENABLE_D3D11_NATIVE
    auto* d3d11 = dynamic_cast<D3D11Renderer*>(item);
#endif
    Logger::info(LogCategory::Video,
        "RENDER_ITEM_ATTACHED item=%p renderer=%p isD3D11=%d "
        "className=%s objectName=%s sessionActive=%d\n",
        static_cast<void*>(item), static_cast<void*>(newRenderer),
#ifdef HAHA_ENABLE_D3D11_NATIVE
        static_cast<int>(d3d11 != nullptr),
#else
        0,
#endif
        item ? item->metaObject()->className() : "null",
        item ? qPrintable(item->objectName()) : "null",
        m_core->isSessionActive() ? 1 : 0);

    // If a session is active, defer renderer replacement until stop completes.
    // Replacing the renderer while playback threads are running risks use-after-free.
    if (m_core->isSessionActive() && m_renderItem && newRenderer != m_renderItem) {
        Logger::info(LogCategory::Video,
            "RENDER_ITEM_DEFERRED reason=session_active — will rebind after stop\n");
        m_pendingRenderItem = item;
        return;
    }
    m_pendingRenderItem = nullptr;

    if (m_renderItem && m_renderItem != newRenderer) {
        m_renderItem = nullptr;
    }
    m_renderItem = newRenderer;
    if (!m_renderItem) return;

#ifdef HAHA_ENABLE_D3D11_NATIVE
    if (d3d11) {
        tryPrepareD3D11Renderer();
    }
#endif
}

void VodController::cleanupPreparedResources() {
    if (m_audioOutput) { m_audioOutput->close(); delete m_audioOutput; m_audioOutput = nullptr; }
    if (m_videoCodecCtx) { avcodec_free_context(&m_videoCodecCtx); m_videoCodecCtx = nullptr; }
    if (m_audioCodecCtx) { avcodec_free_context(&m_audioCodecCtx); m_audioCodecCtx = nullptr; }
    if (m_swrCtx) { swr_free(&m_swrCtx); m_swrCtx = nullptr; }
    m_soundTouch->clear();
}

// =========================================================================
// onOpenSuccess — called from open thread via invokeMethod lambda
//   Assigns the successfully-opened local AVFormatContext to m_borrowedFormatCtx
//   and proceeds with codec setup + playback start.
// =========================================================================
void VodController::handleOpenResult(OpenResult result)
{
    if (!m_core->joinOpenTask(result.sessionId)) return;

    switch (result.status) {
    case OpenResultStatus::Prepared: {
        AVFormatContext* ctx = m_core->borrowPreparedFormatContext(result.sessionId);
        if (!ctx) { m_core->finishStoppedOpen(result.sessionId); return; }
        m_borrowedFormatCtx = ctx;
        if (!finishStartPlayVod()) { cleanupPreparedResources(); m_borrowedFormatCtx = nullptr; m_core->releasePreparedInput(result.sessionId); m_core->failOpen(result.sessionId); return; }
        if (!m_core->completeOpen(result.sessionId)) { cleanupPreparedResources(); m_borrowedFormatCtx = nullptr; m_core->finishStoppedOpen(result.sessionId); return; }
        uint64_t threadSid = result.sessionId;

        DemuxSessionConfig dmxCfg;
        dmxCfg.sessionId = threadSid;
        dmxCfg.videoStreamIndex = m_videoStreamIdx;
        dmxCfg.audioStreamIndex = m_audioStreamIdx;
        DemuxCallbacks dmxCbs;
        dmxCbs.processPendingSeek = [this](uint64_t sid, AVFormatContext* fmtCtx) {
            return processPendingSeekForDemux(sid, fmtCtx);
        };
        // ── ZC-2.2: Renderer readiness barrier before starting threads ──
        // Only gate when zero-copy is actually requested AND renderer is D3D11.
        // Otherwise (VOD_D3D11_ZERO_COPY=0, or CPU renderer), skip immediately.
#ifdef HAHA_ENABLE_D3D11_NATIVE
        {
            const bool zcNeedsD3D11 = (m_zeroCopyState.load(std::memory_order_acquire) != ZeroCopyState::Disabled)
                                      && (dynamic_cast<D3D11Renderer*>(m_renderItem) != nullptr);
            if (zcNeedsD3D11 && !isD3D11SharedRendererReady()) {
                m_rendererWaitStartedUs = 0;
                m_rendererWaitAttempts = 0;
                waitForRendererAndStart(threadSid);
                return;
            }
            if (zcNeedsD3D11) {
                Logger::info(LogCategory::Video,
                    "PLAY_OPEN_RENDERER_READY sid=%llu renderer=%p device=%p\n",
                    (unsigned long long)threadSid,
                    static_cast<void*>(dynamic_cast<D3D11Renderer*>(m_renderItem)),
                    m_d3d11DeviceOwner
                        ? static_cast<void*>(m_d3d11DeviceOwner->device.Get()) : nullptr);
            }
        }
#endif

        // ── Video render path selection ──
        {
            const char* path = "CpuRenderer";
#ifdef HAHA_ENABLE_D3D11_NATIVE
            auto* d3d11 = dynamic_cast<D3D11Renderer*>(m_renderItem);
            if (d3d11 && m_zeroCopyState.load(std::memory_order_acquire) != ZeroCopyState::Disabled)
                path = "D3D11Native";
            else if (d3d11)
                path = "CpuRenderer";
#endif
            Logger::info(LogCategory::Video,
                "VIDEO_RENDER_PATH_SELECTED sid=%llu path=%s rendererClass=%s\n",
                (unsigned long long)threadSid, path,
                m_renderItem ? typeid(*m_renderItem).name() : "null");
        }

        // ── Idempotent thread start ──
        if (m_playbackThreadsStarted && m_threadsStartedSid == threadSid) {
            return;  // already started
        }

        if (!m_core->startDemux(threadSid, dmxCfg, std::move(dmxCbs))) {
            cleanupPreparedResources(); m_borrowedFormatCtx = nullptr;
            m_core->finishStoppedOpen(threadSid); return;
        }

        m_videoDecodeThread = std::thread([this]() {
            Logger::info(LogCategory::Video, "VIDEO_DECODE_WRAPPER_ENTER\n");
            runVideoDecode();
            Logger::info(LogCategory::Video, "VIDEO_DECODE_WRAPPER_AFTER_RUN\n");
            Logger::info(LogCategory::Video, "VIDEO_DECODE_WRAPPER_RETURN\n");
        });
        m_audioDecodeThread = std::thread([this]() { runAudioDecode(); });
        m_videoRenderThread = std::thread([this, threadSid]() { runVideoRender(threadSid); });
        m_playbackThreadsStarted = true;
        m_threadsStartedSid = threadSid;
        break;
    }
    case OpenResultStatus::Failed:
        if (m_core->failOpen(result.sessionId)) emit fetchFailed(QString::fromStdString(result.error));
        break;
    case OpenResultStatus::Aborted:
        m_core->finishStoppedOpen(result.sessionId);
        break;
    }
}

void VodController::togglePause()
{
    if (!m_core->isSessionActive()) return;
    if (m_core->isPaused()) {
        if (!m_core->requestResume()) return;
        if (m_audioOutput)m_audioOutput->resume();
    } else {
        if (!m_core->requestPause()) return;
        if (m_audioOutput)m_audioOutput->pause();
    }
    // signal emitted by PlayerCore callback → Qt::QueuedConnection
}

DemuxSeekOutcome VodController::processPendingSeekForDemux(uint64_t sid, AVFormatContext* fmtCtx) {
    DemuxSeekOutcome outcome;
    SeekRequest req;
    if (!m_core->takePendingSeekForExecution(sid, req)) return outcome;
    outcome.handled = true;

    // Hook implementation delegating Controller-owned resources to Core transaction
    class SeekHooks final : public ISeekExecutionHooks {
        VodController* c; const SeekRequest& r;
    public:
        SeekHooks(VodController* controller, const SeekRequest& req) : c(controller), r(req) {}
        bool enterSeekSafePoint(const SeekRequest&) override { Sleep(30); return true; }
        void leaveSeekSafePoint(const SeekRequest&) override {}
        void flushVideoCodec(const SeekRequest&) override { if (c->m_videoCodecCtx) { std::lock_guard<std::mutex> lk(c->m_videoDecodeMutex); avcodec_flush_buffers(c->m_videoCodecCtx); } }
        void flushAudioCodec(const SeekRequest&) override {
            if (c->m_audioCodecCtx) {
                std::lock_guard<std::mutex> lk(c->m_audioDecodeMutex);
                avcodec_flush_buffers(c->m_audioCodecCtx);
            }
            // Clear SoundTouch so old-gen samples don't leak into new generation
            { std::lock_guard<std::mutex> stLock(c->m_soundTouchMutex); c->m_soundTouch->clear(); }
        }
        void resetAudioClockUs(int64_t targetUs) override { if (c->m_audioOutput) c->m_audioOutput->resetTime((int)(targetUs / AV_TIME_BASE)); }
        void setAudioClipTargetUs(int64_t targetUs) override { c->m_clipTargetSeconds.store((double)(targetUs / AV_TIME_BASE)); c->m_audioClipping.store(true); }
        // Transition 状态现由 PlayerCore 管理。
        void setSeekFlushing(bool) override {}
    };
    SeekHooks hooks(this, req);

    SeekExecutionResult result = m_core->executeSeekTransaction(req, &hooks);
    outcome.succeeded = result.succeeded;
    outcome.aborted = result.aborted;
    return outcome;
}

void VodController::switchAudioTrack(int index)
{
    if (!m_borrowedFormatCtx || !m_audioManager) return;
    if (index < 0 || index >= m_audioManager->trackCount()) return;
    if (index == m_audioManager->currentTrack()) return;

    // Reject if a track switch is already in progress
    bool expected = false;
    if (!m_audioTrackSwitching.compare_exchange_strong(expected, true)) {
        qCDebug(lcVod) << "Audio track switch already in progress, rejecting";
        return;
    }

    // Query target track info WITHOUT committing to AudioManager yet
    const int requestedStreamIdx = m_audioManager->streamIndexForTrack(index);
    if (requestedStreamIdx < 0) {
        m_audioTrackSwitching.store(false);
        return;
    }
    const double requestedTimeBase = av_q2d(m_borrowedFormatCtx->streams[requestedStreamIdx]->time_base);
    const double currentTime = m_audioOutput ? m_audioOutput->getCurrentTime() : 0.0;
    const uint64_t sid = m_core->currentSession();

    // Abort audio packet queue through Core (lifecycle-gated)
    if (!m_core->beginAudioTrackSwitch(sid)) {
        m_audioTrackSwitching.store(false);
        return;
    }

    // Recycle previous finished switch thread
    if (m_audioTrackSwitchThread.joinable()) {
        m_audioTrackSwitchThread.join();
    }

    // RAII guard: always clear the switching flag on scope exit
    struct TrackSwitchGuard {
        std::atomic<bool>& flag;
        ~TrackSwitchGuard() { flag.store(false, std::memory_order_release); }
    };

    m_audioTrackSwitchThread = std::thread([this, sid, index, requestedStreamIdx, requestedTimeBase, currentTime]() {
        TrackSwitchGuard guard{m_audioTrackSwitching};

        // ① Join old audio decode thread
        if (m_audioDecodeThread.joinable()) {
            m_audioDecodeThread.join();
        }

        // ② Session still valid?
        if (m_playbackAbortRequested.load() || !m_core->isSessionActive(sid)) return;

        // ③ Build new codec locally (all-or-nothing)
        AVCodecParameters* par = m_borrowedFormatCtx->streams[requestedStreamIdx]->codecpar;
        const AVCodec* codec = avcodec_find_decoder(par->codec_id);
        if (!codec) return;

        AVCodecContext* newCodecCtx = avcodec_alloc_context3(codec);
        if (!newCodecCtx) return;
        if (avcodec_parameters_to_context(newCodecCtx, par) < 0) {
            avcodec_free_context(&newCodecCtx); return;
        }
        newCodecCtx->thread_count = 1;
        if (avcodec_open2(newCodecCtx, codec, nullptr) < 0) {
            avcodec_free_context(&newCodecCtx); return;
        }

        AVChannelLayout newOutLayout;
        av_channel_layout_default(&newOutLayout, 2);
        SwrContext* newSwrCtx = nullptr;
        if (swr_alloc_set_opts2(&newSwrCtx, &newOutLayout, m_outSampleFmt, m_outSampleRate,
                &newCodecCtx->ch_layout, newCodecCtx->sample_fmt, newCodecCtx->sample_rate, 0, nullptr) < 0
                || swr_init(newSwrCtx) < 0) {
            av_channel_layout_uninit(&newOutLayout);
            if (newSwrCtx) swr_free(&newSwrCtx);
            avcodec_free_context(&newCodecCtx);
            return;
        }

        // ④ Session still valid?
        if (m_playbackAbortRequested.load() || !m_core->isSessionActive(sid)) {
            av_channel_layout_uninit(&newOutLayout);
            swr_free(&newSwrCtx);
            avcodec_free_context(&newCodecCtx);
            return;
        }

        // ⑤ Update Demux stream index BEFORE completing switch
        //    AudioPacketQueue is still aborted → Demux can't push old packets
        if (!m_core->updateActiveAudioStream(sid, requestedStreamIdx)) {
            av_channel_layout_uninit(&newOutLayout);
            swr_free(&newSwrCtx);
            avcodec_free_context(&newCodecCtx);
            return;
        }

        // ⑥ Complete switch: clear+reset AudioPacketQueue + AudioPcmQueue
        if (!m_core->completeAudioTrackSwitch(sid)) {
            av_channel_layout_uninit(&newOutLayout);
            swr_free(&newSwrCtx);
            avcodec_free_context(&newCodecCtx);
            return;
        }

        // ⑦ Atomically replace member codec/swr (ownership transfers to Controller)
        {
            std::lock_guard<std::mutex> lock(m_audioDecodeMutex);
            if (m_audioCodecCtx) {
                avcodec_flush_buffers(m_audioCodecCtx);
                avcodec_free_context(&m_audioCodecCtx);
            }
            m_audioCodecCtx = newCodecCtx;
            newCodecCtx = nullptr;  // ownership transferred

            if (m_swrCtx) { swr_free(&m_swrCtx); m_swrCtx = nullptr; }
            m_swrCtx = newSwrCtx;
            newSwrCtx = nullptr;    // ownership transferred

            // Replace channel layout
            av_channel_layout_uninit(&m_outChannelLayout);
            m_outChannelLayout = newOutLayout;
        }

        // ⑧ Publish Controller state
        m_audioStreamIdx = requestedStreamIdx;
        m_audioTimeBase  = requestedTimeBase;

        // Commit AudioManager state (simple int/float writes, posted to main thread for Qt safety)
        QMetaObject::invokeMethod(this, [this, index]() {
            m_audioManager->switchTrack(index, m_borrowedFormatCtx);
        }, Qt::QueuedConnection);

        if (m_audioOutput) m_audioOutput->resetTime(currentTime);

        // ⑨ Final session check before launching new thread
        if (m_playbackAbortRequested.load() || !m_core->isSessionActive(sid)) {
            // Codec ownership already transferred to members — stopPlayVod will free them
            return;
        }

        // ⑩ Launch new audio decode thread
        m_audioDecodeThread = std::thread([this]() { runAudioDecode(); });
    });
}

void VodController::seekRelative(int seconds)
{
    seekRelativeTagged(seconds, QString("legacy"));
}

// ── Shared seek submission ──────────────────────────────────
void VodController::submitSeekToSeconds(int targetSec, const QString& source)
{
    if (!m_borrowedFormatCtx || !m_core->isSessionActive()) return;

    int totalDuration = (m_borrowedFormatCtx->duration != AV_NOPTS_VALUE) ? (int)(m_borrowedFormatCtx->duration / AV_TIME_BASE) : 0;
    if (targetSec < 0) targetSec = 0;
    else if (totalDuration > 0 && targetSec >= totalDuration) targetSec = totalDuration - 2;

    // ── Diagnostics: interaction ID ──
    uint64_t iid;
    int callIdx;
    if (m_diagGestureActive && source == "sliderCommit") {
        iid = m_diagCurrentInteractionId;
        callIdx = m_diagGestureCallCount++;
    } else {
        iid = ++m_diagInteractionSeq;
        callIdx = 1;
    }
    Logger::info(LogCategory::Vod,
        "SEEK_INPUT iid=%llu call=%d src=%s target=%d",
        (unsigned long long)iid, callIdx, qPrintable(source), targetSec);

    SeekSubmitResult result = m_core->submitSeek(m_core->currentSession(), (int64_t)targetSec * AV_TIME_BASE);
    Logger::info(LogCategory::Vod,
        "SEEK_SUBMIT_RESULT iid=%llu call=%d accepted=%d seq=%llu target=%d busy=%d",
        (unsigned long long)iid, callIdx, result.accepted(),
        (unsigned long long)result.requestSequence, targetSec,
        result.status == SeekSubmitStatus::Busy);

    if (!result.accepted()) return;

    {
        uint64_t seekSid = m_core->currentSession();
        if (m_core->clearPlaybackEnded(seekSid)) {
            if (m_core->requestResume() && m_audioOutput) m_audioOutput->resume();
        }
    }
}

void VodController::seekToTagged(int targetSeconds, const QString& source)
{
    submitSeekToSeconds(targetSeconds, source);
}

void VodController::seekRelativeTagged(int seconds, const QString& source)
{
    double currentTime = m_audioOutput ? m_audioOutput->getCurrentTime() : 0.0;
    int targetSec = static_cast<int>(currentTime) + seconds;
    submitSeekToSeconds(targetSec, source);
}

void VodController::diagSeekGestureBegin(const QString& source)
{
    m_diagCurrentInteractionId = ++m_diagInteractionSeq;
    m_diagGestureCallCount = 0;
    m_diagGestureActive = true;
    Logger::info(LogCategory::Vod, "SEEK_GESTURE_BEGIN iid=%llu src=%s",
        (unsigned long long)m_diagCurrentInteractionId, qPrintable(source));
}

void VodController::diagSeekGestureEnd(const QString& source)
{
    if (!m_diagGestureActive) return;
    m_diagGestureActive = false;
    Logger::info(LogCategory::Vod, "SEEK_GESTURE_END iid=%llu src=%s totalCalls=%d",
        (unsigned long long)m_diagCurrentInteractionId, qPrintable(source), m_diagGestureCallCount);
}

void VodController::setVolume(double volume)
{
    if (volume < 0.0) volume = 0.0; else if (volume > 1.0) volume = 1.0;
    m_volume = volume;
    if (m_audioOutput)m_audioOutput->setVolume(m_volume);
}

void VodController::setSpeed(double speed)
{
    if (speed < 0.25 || speed > 4.0) return;
    int pct = (int)(speed * 100.0 + 0.5);
    m_speedPercent.store(pct, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_soundTouchMutex);
        m_soundTouch->clear();
        m_soundTouch->setTempo(speed);
        // 预喂一帧静音，触发冷启动，真实 PCM 到来时 ST 已预热
        if (speed != 1.0) {
            static const int16_t silence[4096 * 2] = {};
            m_soundTouch->putSamples((const soundtouch::SAMPLETYPE*)silence, 4096);
        }
    }
    // 路线A：不清任何队列，时钟自然过渡。水位控制保证切速后 ≤200ms 惯性
    if (m_audioOutput)
        m_audioOutput->setSpeed(speed);
    qCDebug(lcVod) << "【倍速】Tempo=" << speed << " useST=" << (pct != 100);
}

