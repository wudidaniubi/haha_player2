#include "PlayerCore.h"
#include "Logger.h"
#include "BufferController.h"
#include <chrono>
#include <cstdlib>
#include <system_error>
#include <thread>
extern "C" {
#include <libavformat/avformat.h>
}

namespace {
    static constexpr int kAudioPacketLimitBytes = 1 * 1024 * 1024;
    static constexpr int kVideoPacketLimitBytes = 15 * 1024 * 1024;
    static constexpr int kBufferSoftFullPermille = 900;

    void sleepForMs(int ms) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
}

static int ioInterruptCallback(void* opaque) {
    auto* ctx = static_cast<IOInterruptContext*>(opaque);
    if (!ctx) return 0;
    // Stop/abort: always interrupt
    if (ctx->abortRequested.load(std::memory_order_acquire)) return 1;

    IOPhase phase = ctx->phase.load(std::memory_order_acquire);
    switch (phase) {
    case IOPhase::Open:
        if (ctx->openTimeoutUs <= 0) return 0;
        if (diagSteadyNowUs() - ctx->openStartUs >= ctx->openTimeoutUs) {
            ctx->timeoutReached.store(true, std::memory_order_release);
            return 1;
        }
        return 0;
    case IOPhase::ReadFrame:
        // Seek wake: interrupt blocking HTTP read
        if (ctx->seekInterruptRequested.load(std::memory_order_acquire)) return 1;
        return 0;
    case IOPhase::Idle:
    case IOPhase::Seek:
    default:
        return 0;
    }
}

void AVFormatContextDeleter::operator()(AVFormatContext* ctx) const noexcept {
    if (ctx) avformat_close_input(&ctx);
}

PlayerCore::PlayerCore() = default;
PlayerCore::~PlayerCore() {
    std::unique_ptr<DemuxTask> task;
    std::shared_ptr<IOInterruptContext> interrupt;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        task = std::move(m_demuxTask); interrupt = m_ioInterruptContext; }
    if (task) {
        Logger::warn(LogCategory::Vod, "CORE_DTOR_WITH_LIVE_DEMUX sid=%llu\n", (unsigned long long)task->sessionId);
        task->abortRequested.store(true, std::memory_order_release);
        if (interrupt) interrupt->abortRequested.store(true, std::memory_order_release);
        m_videoTrackBuffer.abort(); m_audioTrackBuffer.abort();
        m_videoFrameQueue.abort(); m_audioPcmQueue.abort();
        if (task->thread.joinable()) task->thread.join();
    }
}

// ── emit helpers ──
void PlayerCore::emitState(PlayerState s) {
    std::function<void(PlayerState)> cb;
    { std::lock_guard<std::mutex> lk(m_cbMutex); cb = m_callbacks.onStateChanged; }
    if (cb) cb(s);
}
void PlayerCore::emitPausedChanged(bool p) {
    std::function<void(bool)> cb;
    { std::lock_guard<std::mutex> lk(m_cbMutex); cb = m_callbacks.onPausedChanged; }
    if (cb) cb(p);
}
void PlayerCore::emitEndedChanged(bool e) {
    std::function<void(bool)> cb;
    { std::lock_guard<std::mutex> lk(m_cbMutex); cb = m_callbacks.onEndedChanged; }
    if (cb) cb(e);
}
void PlayerCore::emitOpenResult(OpenResult r) {
    std::function<void(OpenResult)> cb;
    { std::lock_guard<std::mutex> lk(m_cbMutex); cb = m_callbacks.onOpenResult; }
    if (cb) cb(std::move(r));
}

void PlayerCore::setCallbacks(PlayerCallbacks cbs) {
    std::lock_guard<std::mutex> lk(m_cbMutex);
    m_callbacks = std::move(cbs);
}
void PlayerCore::clearCallbacks() {
    std::lock_guard<std::mutex> lk(m_cbMutex);
    m_callbacks = {};
}

// ── Lifecycle ────────────────────────────────────────────────
SessionId PlayerCore::beginOpen() {
    // ── Parse AV Preroll config once ──
    {
        static bool configParsed = false;
        if (!configParsed) {
            configParsed = true;
            const char* v = std::getenv("PLAYER_AV_PREROLL_ENABLE");
            const char* source = "default";
            if (v) {
                if (v[0] == '0' && v[1] == '\0') {
                    m_avPrerollConfiguredEnabled = false; source = "environment";
                } else if (v[0] == '1' && v[1] == '\0') {
                    m_avPrerollConfiguredEnabled = true; source = "environment";
                } else {
                    m_avPrerollConfiguredEnabled = false; source = "environment_invalid";
                }
            } else {
                m_avPrerollConfiguredEnabled = false; // default OFF until P0-1B
            }
            Logger::info(LogCategory::Vod,
                "AV_PREROLL_CONFIG configuredEnabled=%d source=%s rawValue=%s",
                (int)m_avPrerollConfiguredEnabled, source, v ? v : "(unset)");
            // Warn about legacy env vars
            if (std::getenv("PLAYER_TEST_AUDIO_HOLD_ENFORCE") ||
                std::getenv("PLAYER_TEST_PREROLL_VIDEO_PATH")) {
                Logger::warn(LogCategory::Vod,
                    "AV_PREROLL_LEGACY_CONFIG_IGNORED: use PLAYER_AV_PREROLL_ENABLE instead");
            }
        }
    }

    SessionId sid = 0;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Idle && m_state != PlayerState::Error) return 0;
        sid = ++m_sessionId;
        m_paused.store(false, std::memory_order_release);
        m_ended.store(false, std::memory_order_release);
        m_seekTransitionActive.store(false, std::memory_order_release);
        m_state = PlayerState::Opening;
        // Reset all seek session state (lifecycleMutex held → acquire seekMutex)
        resetSeekStateForNewSession(sid); }
    Logger::info(LogCategory::Vod, "CORE_BEGIN_OPEN accepted=1 sid=%llu\n", (unsigned long long)sid);
    emitState(PlayerState::Opening);
    return sid;
}

bool PlayerCore::completeOpen(uint64_t sid) {
    bool ok = false;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state == PlayerState::Opening && sid == m_sessionId) { m_openPrepared = false; m_state = PlayerState::Active; ok = true; } }
    Logger::info(LogCategory::Vod, "CORE_COMPLETE_OPEN accepted=%d sid=%llu\n", (int)ok, (unsigned long long)sid);
    if (ok) emitState(PlayerState::Active);
    return ok;
}

bool PlayerCore::failOpen(uint64_t sid) {
    bool ok = false;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state == PlayerState::Opening && sid == m_sessionId) {
            m_openPrepared = false; m_formatCtx.reset(); m_state = PlayerState::Error; ok = true; } }
    Logger::info(LogCategory::Vod, "CORE_FAIL_OPEN accepted=%d sid=%llu\n", (int)ok, (unsigned long long)sid);
    if (ok) emitState(PlayerState::Error);
    return ok;
}

StopResult PlayerCore::requestStop() {
    StopResult r; bool wasPaused = false, wasEnded = false;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state == PlayerState::Idle || m_state == PlayerState::Stopping || m_state == PlayerState::Error) return r;
        r.accepted = true; r.previousState = m_state;
        r.stoppedSessionId = m_sessionId; m_stoppingSessionId = m_sessionId;
        wasPaused = m_paused.exchange(false, std::memory_order_acq_rel);
        wasEnded  = m_ended.exchange(false, std::memory_order_acq_rel);
        // Abort in-flight open + playback I/O
        if (m_openTask && m_openTask->interrupt)
            m_openTask->interrupt->abortRequested.store(true, std::memory_order_release);
        if (m_ioInterruptContext)
            m_ioInterruptContext->abortRequested.store(true, std::memory_order_release);
        ++m_sessionId; m_state = PlayerState::Stopping; }
    // Clean pending seek (executing seek finishes via abort + join)
    if (r.accepted) {
        std::lock_guard<std::mutex> lk(m_seekMutex); m_pendingSeek.reset(); m_deferredSeek.reset();
        cancelPrerollGate("stop");
        cancelActiveAudioPreroll(AudioPrerollTerminalReason::Stop);
        if (m_ioInterruptContext) {
            m_ioInterruptContext->seekInterruptRequested.store(false, std::memory_order_release);
            m_ioInterruptContext->abortRequested.store(true, std::memory_order_release);
        }
    }
    Logger::info(LogCategory::Vod, "CORE_REQUEST_STOP accepted=%d prev=%d\n", (int)r.accepted, (int)r.previousState);
    if (wasPaused) emitPausedChanged(false);
    if (wasEnded)  emitEndedChanged(false);
    emitState(PlayerState::Stopping);
    return r;
}

bool PlayerCore::markStopped() {
    bool ok = false;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state == PlayerState::Stopping) { m_stoppingSessionId = 0; m_state = PlayerState::Idle; ok = true; } }
    Logger::info(LogCategory::Vod, "CORE_MARK_STOPPED accepted=%d\n", (int)ok);
    if (ok) emitState(PlayerState::Idle);
    return ok;
}

bool PlayerCore::completeStoppedOpen(uint64_t sid) {
    bool ok = false;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state == PlayerState::Stopping && m_stoppingSessionId == sid && sid != 0)
            { m_stoppingSessionId = 0; m_state = PlayerState::Idle; ok = true; } }
    Logger::info(LogCategory::Vod, "CORE_COMPLETE_STOPPED_OPEN accepted=%d sid=%llu\n", (int)ok, (unsigned long long)sid);
    if (ok) emitState(PlayerState::Idle);
    return ok;
}

bool PlayerCore::finishStoppedOpen(uint64_t stoppedSid) {
    FormatContextPtr ctx; std::shared_ptr<IOInterruptContext> interrupt;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Stopping || m_stoppingSessionId != stoppedSid) return false;
        m_openPrepared = false; ctx = std::move(m_formatCtx); interrupt = std::move(m_ioInterruptContext); }
    ctx.reset(); interrupt.reset();
    bool ok = false;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state == PlayerState::Stopping && m_stoppingSessionId == stoppedSid)
            { m_stoppingSessionId = 0; m_state = PlayerState::Idle; ok = true; } }
    Logger::info(LogCategory::Vod, "CORE_FINISH_STOPPED_OPEN accepted=%d sid=%llu\n", (int)ok, (unsigned long long)stoppedSid);
    if (ok) emitState(PlayerState::Idle);
    return ok;
}

bool PlayerCore::finishActiveStop(uint64_t stoppedSid) {
    FormatContextPtr ctx; std::shared_ptr<IOInterruptContext> interrupt;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Stopping || m_stoppingSessionId != stoppedSid) return false;
        ctx = std::move(m_formatCtx); interrupt = std::move(m_ioInterruptContext); m_openPrepared = false; }
    ctx.reset(); interrupt.reset();
    bool ok = false;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state == PlayerState::Stopping && m_stoppingSessionId == stoppedSid)
            { m_stoppingSessionId = 0; m_state = PlayerState::Idle; ok = true; } }
    Logger::info(LogCategory::Vod, "CORE_FINISH_ACTIVE_STOP accepted=%d sid=%llu\n", (int)ok, (unsigned long long)stoppedSid);
    if (ok) {
        m_audioTrackBuffer.resetStatistics();
        m_videoTrackBuffer.resetStatistics();
    }
    if (ok) emitState(PlayerState::Idle);
    return ok;
}

// ── Open ─────────────────────────────────────────────────────
void PlayerCore::openThreadFunc(uint64_t sid, const OpenRequest& request, std::shared_ptr<IOInterruptContext> interrupt) {
    OpenResult result; result.sessionId = sid;
    AVFormatContext* localCtx = avformat_alloc_context();
    if (!localCtx) { result.status = OpenResultStatus::Failed; result.error = "alloc context failed"; goto done; }
    localCtx->interrupt_callback.callback = ioInterruptCallback;
    localCtx->interrupt_callback.opaque = interrupt.get();
    interrupt->openStartUs = diagSteadyNowUs();
    interrupt->openTimeoutUs = request.timeoutUs;

    result.ffmpegError = avformat_open_input(&localCtx, request.url.c_str(), nullptr, nullptr);
    if (result.ffmpegError != 0) {
        if (interrupt->abortRequested.load()) result.status = OpenResultStatus::Aborted;
        else { result.status = OpenResultStatus::Failed; result.error = "Cannot open input"; }
        goto done;
    }
    if (interrupt->abortRequested.load()) { result.status = OpenResultStatus::Aborted; goto done; }
    if (avformat_find_stream_info(localCtx, nullptr) < 0) {
        result.status = OpenResultStatus::Failed; result.error = "Cannot get stream info"; goto done;
    }
    if (interrupt->abortRequested.load()) { result.status = OpenResultStatus::Aborted; goto done; }

    // Open phase complete — disable timeout, keep abort for playback
    interrupt->phase.store(IOPhase::Idle, std::memory_order_release);
    interrupt->timeoutReached.store(false, std::memory_order_release);

    // Success — submit to Core under lock
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state == PlayerState::Opening && sid == m_sessionId) {
            m_formatCtx.reset(localCtx); localCtx = nullptr;
            m_ioInterruptContext = interrupt;
            // Re-register for playback: openPhase=false disables timeout, abort only
            m_formatCtx->interrupt_callback.callback = ioInterruptCallback;
            m_formatCtx->interrupt_callback.opaque = interrupt.get();
            m_openPrepared = true; result.status = OpenResultStatus::Prepared;
        } else { result.status = OpenResultStatus::Aborted; } }

done:
    if (localCtx) avformat_close_input(&localCtx);
    emitOpenResult(std::move(result));
}

bool PlayerCore::startOpen(uint64_t sid, const OpenRequest& request) {
    bool createFailed = false;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Opening || m_sessionId != sid || m_openTask) return false;
        m_openTask = std::make_unique<OpenTask>();
        m_openTask->sessionId = sid;
        m_openTask->interrupt = std::make_shared<IOInterruptContext>();
        auto interrupt = m_openTask->interrupt;
        try { m_openTask->thread = std::thread(&PlayerCore::openThreadFunc, this, sid, request, interrupt); }
        catch (const std::system_error&) { m_openTask.reset(); createFailed = true; }
    }
    if (createFailed) { failOpen(sid); return false; }
    return true;
}

bool PlayerCore::joinOpenTask(uint64_t sid) {
    std::thread t;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (!m_openTask || m_openTask->sessionId != sid) return false;
        t = std::move(m_openTask->thread); m_openTask.reset(); }
    if (t.joinable()) t.join();
    return true;
}

AVFormatContext* PlayerCore::borrowPreparedFormatContext(uint64_t sid) {
    std::lock_guard<std::mutex> lock(m_lifecycleMutex);
    if (m_state == PlayerState::Opening && sid == m_sessionId && m_openPrepared && m_formatCtx)
        return m_formatCtx.get();
    return nullptr;
}

bool PlayerCore::releasePreparedInput(uint64_t sid) {
    FormatContextPtr ctx; std::shared_ptr<IOInterruptContext> interrupt;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Opening || m_sessionId != sid || !m_openPrepared) return false;
        m_openPrepared = false; ctx = std::move(m_formatCtx); interrupt = std::move(m_ioInterruptContext); }
    ctx.reset(); interrupt.reset();
    return true;
}

// ── Pause / Resume ──
bool PlayerCore::requestPause() {
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Active || m_paused.load(std::memory_order_relaxed)) return false;
        m_paused.store(true, std::memory_order_release); }
    emitPausedChanged(true); return true;
}
bool PlayerCore::requestResume() {
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Active || !m_paused.load(std::memory_order_relaxed)) return false;
        m_paused.store(false, std::memory_order_release); }
    emitPausedChanged(false); return true;
}
bool PlayerCore::isPaused() const { return m_paused.load(std::memory_order_acquire); }

// ── Playback Ended ──
bool PlayerCore::markPlaybackEnded(uint64_t sid) {
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Active || sid != m_sessionId || m_ended.load()) return false;
        m_ended.store(true, std::memory_order_release); }
    emitEndedChanged(true); return true;
}
bool PlayerCore::clearPlaybackEnded(uint64_t sid) {
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Active || sid != m_sessionId || !m_ended.load()) return false;
        m_ended.store(false, std::memory_order_release); }
    emitEndedChanged(false); return true;
}
bool PlayerCore::isPlaybackEnded() const { return m_ended.load(std::memory_order_acquire); }

// ── Unified Queue Lifecycle ──────────────────────────────────
AudioTrackBuffer& PlayerCore::audioTrackBuffer()  { return m_audioTrackBuffer; }
VideoTrackBuffer& PlayerCore::videoTrackBuffer()  { return m_videoTrackBuffer; }
AudioTrackBuffer& PlayerCore::audioPacketQueue()  { return m_audioTrackBuffer; }
VideoTrackBuffer& PlayerCore::videoPacketQueue()  { return m_videoTrackBuffer; }
AVFrameQueue&  PlayerCore::videoFrameQueue() { return m_videoFrameQueue; }
AudioFrameQueue& PlayerCore::audioPcmQueue()  { return m_audioPcmQueue; }

void PlayerCore::preparePlaybackQueues(uint64_t sid) {
    std::lock_guard<std::mutex> lk(m_queueLifecycleMutex);
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Opening || m_sessionId != sid) return; }
    m_videoTrackBuffer.clear(); m_videoTrackBuffer.reset();
    m_audioTrackBuffer.clear(); m_audioTrackBuffer.reset();
    m_videoFrameQueue.clear();  m_videoFrameQueue.reset();
    m_audioPcmQueue.clear();    m_audioPcmQueue.reset();
}

bool PlayerCore::clearPlaybackQueuesForSuccessfulSeek(uint64_t sid, uint64_t generation) {
    std::lock_guard<std::mutex> lk(m_queueLifecycleMutex);
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        // Must still be the same Active session; no pending Stop
        if (m_state != PlayerState::Active || m_sessionId != sid) return false; }
    (void)generation; // reserved for C2.2.2-B Generation propagation
    m_videoTrackBuffer.clear(); m_videoTrackBuffer.reset();
    m_audioTrackBuffer.clear(); m_audioTrackBuffer.reset();
    m_videoFrameQueue.clear();  m_videoFrameQueue.reset();
    m_audioPcmQueue.clear();    m_audioPcmQueue.reset();
    return true;
}

void PlayerCore::abortPlaybackQueues(uint64_t stoppedSid) {
    std::lock_guard<std::mutex> lk(m_queueLifecycleMutex);
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Stopping || m_stoppingSessionId != stoppedSid) return; }
    m_videoTrackBuffer.abort();
    m_audioTrackBuffer.abort();
    m_videoFrameQueue.abort();
    m_audioPcmQueue.abort();
}

void PlayerCore::clearStoppedPlaybackQueues(uint64_t stoppedSid) {
    std::lock_guard<std::mutex> lk(m_queueLifecycleMutex);
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Stopping || m_stoppingSessionId != stoppedSid) return; }

    // ── M1: log stats before clearing (all threads joined, concurrency quiesced) ──
    {
        auto audioStats = m_audioTrackBuffer.statistics();
        Logger::info(LogCategory::Vod,
            "TRACK_BUFFER_STATS track=audio currentBytes=%d packetCount=%d peakBytes=%llu pushCount=%llu pushBytes=%llu popCount=%llu popBytes=%llu",
            audioStats.currentBytes, audioStats.packetCount,
            (unsigned long long)audioStats.peakBytes, (unsigned long long)audioStats.pushCount,
            (unsigned long long)audioStats.pushBytes, (unsigned long long)audioStats.popCount,
            (unsigned long long)audioStats.popBytes);
        auto videoStats = m_videoTrackBuffer.statistics();
        Logger::info(LogCategory::Vod,
            "TRACK_BUFFER_STATS track=video currentBytes=%d packetCount=%d peakBytes=%llu pushCount=%llu pushBytes=%llu popCount=%llu popBytes=%llu",
            videoStats.currentBytes, videoStats.packetCount,
            (unsigned long long)videoStats.peakBytes, (unsigned long long)videoStats.pushCount,
            (unsigned long long)videoStats.pushBytes, (unsigned long long)videoStats.popCount,
            (unsigned long long)videoStats.popBytes);
    }

    Logger::info(LogCategory::Vod, "PLAYBACK_QUEUES_CLEAR_BEGIN\n");
    m_videoTrackBuffer.clear();
    m_audioTrackBuffer.clear();
    m_videoFrameQueue.clear();
    m_audioPcmQueue.clear();
    Logger::info(LogCategory::Vod, "PLAYBACK_QUEUES_CLEAR_END\n");
}

// ── Audio Track Switch ──────────────────────────────────────
bool PlayerCore::beginAudioTrackSwitch(uint64_t sid) {
    std::lock_guard<std::mutex> lk(m_queueLifecycleMutex);
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Active || m_sessionId != sid) return false; }
    m_audioTrackBuffer.abort();
    return true;
}

bool PlayerCore::completeAudioTrackSwitch(uint64_t sid) {
    std::lock_guard<std::mutex> lk(m_queueLifecycleMutex);
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Active || m_sessionId != sid) return false; }
    m_audioTrackBuffer.clear(); m_audioTrackBuffer.reset();
    m_audioPcmQueue.clear();    m_audioPcmQueue.reset();
    return true;
}

bool PlayerCore::updateActiveAudioStream(uint64_t sid, int streamIndex) {
    std::lock_guard<std::mutex> lock(m_lifecycleMutex);
    if (m_state != PlayerState::Active || m_sessionId != sid) return false;
    m_activeAudioStreamIndex.store(streamIndex, std::memory_order_release);
    return true;
}

// ── Preroll Gate state helpers ─────────────────────────────

static const char* prerollGateStateName(PrerollGateState s) {
    switch (s) {
    case PrerollGateState::Inactive:   return "Inactive";
    case PrerollGateState::Waiting:    return "Waiting";
    case PrerollGateState::Opened:     return "Opened";
    case PrerollGateState::Submitting: return "Submitting";
    case PrerollGateState::Committed:  return "Committed";
    case PrerollGateState::Cancelled:  return "Cancelled";
    case PrerollGateState::Bypassed:   return "Bypassed";
    default: return "Unknown";
    }
}

static bool isCancellablePrerollGateState(PrerollGateState state) {
    return state == PrerollGateState::Waiting ||
           state == PrerollGateState::Opened ||
           state == PrerollGateState::Submitting ||
           state == PrerollGateState::Bypassed;
}

// ── Seek Preroll Gate ────────────────────────────────────────
void PlayerCore::initPrerollGate(SessionId sid, SeekGeneration gen, uint64_t seq, int64_t targetUs,
                                 bool requireAudio, bool requireVideo) {
    SeekPrerollSnapshot oldCancelSnap;
    bool shouldLogOldCancel = false;
    SeekPrerollSnapshot newSnap;

    {
        std::lock_guard<std::mutex> lk(m_prerollMutex);

        // If old Gate is still cancellable, give it a unique terminal state first
        if (isCancellablePrerollGateState(m_prerollGate.state)) {
            oldCancelSnap = {m_prerollGate.sid, m_prerollGate.gen, m_prerollGate.seq, m_prerollGate.targetUs,
                             PrerollGateState::Cancelled,
                             m_prerollGate.requireAudio, m_prerollGate.requireVideo,
                             m_prerollGate.audioReady, m_prerollGate.audioReadyPtsUs, m_prerollGate.audioReadyEventUs,
                             m_prerollGate.videoReady, m_prerollGate.videoReadyPtsUs, m_prerollGate.videoReadyEventUs,
                             m_prerollGate.commonStartUs, m_prerollGate.beginEventUs};
            m_prerollGate.state = PrerollGateState::Cancelled;
            shouldLogOldCancel = true;
        }

        // Init new Gate (state=Waiting, all Ready fields cleared)
        m_prerollGate.state = PrerollGateState::Waiting;
        m_prerollGate.sid = sid;
        m_prerollGate.gen = gen;
        m_prerollGate.seq = seq;
        m_prerollGate.targetUs = targetUs;
        m_prerollGate.requireAudio = requireAudio;
        m_prerollGate.requireVideo = requireVideo;
        m_prerollGate.audioReady = false; m_prerollGate.audioReadyPtsUs = 0; m_prerollGate.audioReadyEventUs = 0;
        m_prerollGate.videoReady = false; m_prerollGate.videoReadyPtsUs = 0; m_prerollGate.videoReadyEventUs = 0;
        m_prerollGate.commonStartUs = 0;
        m_prerollGate.beginEventUs = diagSteadyNowUs();

        newSnap = {m_prerollGate.sid, m_prerollGate.gen, m_prerollGate.seq, m_prerollGate.targetUs,
                   m_prerollGate.state,
                   m_prerollGate.requireAudio, m_prerollGate.requireVideo,
                   m_prerollGate.audioReady, m_prerollGate.audioReadyPtsUs, m_prerollGate.audioReadyEventUs,
                   m_prerollGate.videoReady, m_prerollGate.videoReadyPtsUs, m_prerollGate.videoReadyEventUs,
                   m_prerollGate.commonStartUs, m_prerollGate.beginEventUs};
    }

    if (shouldLogOldCancel) {
        Logger::info(LogCategory::Vod,
            "AV_GATE_CANCELLED sid=%llu gen=%llu seq=%llu reason=superseded_by_new_generation audioReady=%d videoReady=%d",
            (unsigned long long)oldCancelSnap.sid, (unsigned long long)oldCancelSnap.gen,
            (unsigned long long)oldCancelSnap.seq,
            (int)oldCancelSnap.audioReady, (int)oldCancelSnap.videoReady);
    }

    Logger::info(LogCategory::Vod,
        "AV_GATE_BEGIN sid=%llu gen=%llu seq=%llu targetUs=%lld requireAudio=%d requireVideo=%d",
        (unsigned long long)newSnap.sid, (unsigned long long)newSnap.gen,
        (unsigned long long)newSnap.seq, (long long)newSnap.targetUs,
        (int)newSnap.requireAudio, (int)newSnap.requireVideo);
}

void PlayerCore::cancelPrerollGate(const char* reason) {
    SeekPrerollSnapshot snap;
    bool shouldLog = false;

    {
        std::lock_guard<std::mutex> lk(m_prerollMutex);

        // Only cancellable → Cancelled; ignore Inactive / Committed / already Cancelled
        if (!isCancellablePrerollGateState(m_prerollGate.state)) return;

        snap = {m_prerollGate.sid, m_prerollGate.gen, m_prerollGate.seq, m_prerollGate.targetUs,
                PrerollGateState::Cancelled,
                m_prerollGate.requireAudio, m_prerollGate.requireVideo,
                m_prerollGate.audioReady, m_prerollGate.audioReadyPtsUs, m_prerollGate.audioReadyEventUs,
                m_prerollGate.videoReady, m_prerollGate.videoReadyPtsUs, m_prerollGate.videoReadyEventUs,
                m_prerollGate.commonStartUs, m_prerollGate.beginEventUs};
        m_prerollGate.state = PrerollGateState::Cancelled;
        shouldLog = true;
    }

    if (shouldLog) {
        Logger::info(LogCategory::Vod,
            "AV_GATE_CANCELLED sid=%llu gen=%llu seq=%llu reason=%s audioReady=%d videoReady=%d",
            (unsigned long long)snap.sid, (unsigned long long)snap.gen,
            (unsigned long long)snap.seq, reason,
            (int)snap.audioReady, (int)snap.videoReady);
    }
}

bool PlayerCore::isPrerollGateCancelledFor(SessionId sid, SeekGeneration gen) const {
    std::lock_guard<std::mutex> lk(m_prerollMutex);

    // Gate belongs to a different session/generation → cancel old pending frame
    if (m_prerollGate.sid != sid || m_prerollGate.gen != gen) return true;

    switch (m_prerollGate.state) {
    case PrerollGateState::Waiting:
    case PrerollGateState::Opened:
    case PrerollGateState::Submitting:
    case PrerollGateState::Committed:
    case PrerollGateState::Bypassed:
        return false;
    case PrerollGateState::Inactive:
    case PrerollGateState::Cancelled:
        return true;
    }

    // Future-proof: unknown state → cancel
    return true;
}

PlayerCore::PrerollEarlyDropDecision PlayerCore::evaluatePrerollEarlyDrop(
    SessionId sid, SeekGeneration gen, int64_t framePtsUs) const
{
    std::lock_guard<std::mutex> lk(m_prerollMutex);

    // Seek/Stop in progress — gate may be stale, don't prune
    if (m_seekTransitionActive.load(std::memory_order_acquire))
        return PrerollEarlyDropDecision::Inactive;

    // Identity mismatch — gate belongs to a different session/generation
    if (m_prerollGate.sid != sid || m_prerollGate.gen != gen)
        return PrerollEarlyDropDecision::Inactive;

    // Only Waiting (audio+video not yet both ready) and Opened (both ready
    // but no frame reserved) are safe for pruning.  Submitting/Committed
    // mean a frame has already been selected; Bypassed means let everything
    // through; Cancelled/Inactive mean no active gate.
    if (m_prerollGate.state != PrerollGateState::Waiting &&
        m_prerollGate.state != PrerollGateState::Opened)
        return PrerollEarlyDropDecision::Inactive;

    // Cannot determine — let the original Gate handle it downstream
    if (framePtsUs == AV_NOPTS_VALUE)
        return PrerollEarlyDropDecision::Keep;

    // Single-snapshot comparison: framePtsUs vs current targetUs under lock.
    // This closes the TOCTOU window — both the Gate state and targetUs are
    // read in the same critical section.
    return framePtsUs < m_prerollGate.targetUs
        ? PrerollEarlyDropDecision::Drop
        : PrerollEarlyDropDecision::Keep;
}

bool PlayerCore::isPrerollGateSubmittingFor(SessionId sid, SeekGeneration gen) const {
    std::lock_guard<std::mutex> lk(m_prerollMutex);
    return m_prerollGate.sid == sid && m_prerollGate.gen == gen &&
           m_prerollGate.state == PrerollGateState::Submitting;
}

static const char* audioPrerollStateName(AudioPrerollState state);
static const char* audioPrerollReasonName(AudioPrerollTerminalReason reason);

bool PlayerCore::cancelPrerollGateForSubmitFailure(
    SessionId sid, SeekGeneration gen, const char* reason)
{
    bool gateCancelled = false;
    bool audioFailed = false;
    bool needWake = false;
    SeekPrerollSnapshot gateLog;
    AudioPrerollSnapshot audioLog;

    {
        std::scoped_lock lock(m_prerollMutex, m_audioPrerollMutex);

        if (m_prerollGate.sid != sid || m_prerollGate.gen != gen) return false;
        if (m_prerollGate.state != PrerollGateState::Submitting) return false;

        gateLog = {m_prerollGate.sid, m_prerollGate.gen, m_prerollGate.seq, m_prerollGate.targetUs,
                   PrerollGateState::Cancelled,
                   m_prerollGate.requireAudio, m_prerollGate.requireVideo,
                   m_prerollGate.audioReady, m_prerollGate.audioReadyPtsUs, m_prerollGate.audioReadyEventUs,
                   m_prerollGate.videoReady, m_prerollGate.videoReadyPtsUs, m_prerollGate.videoReadyEventUs,
                   m_prerollGate.commonStartUs, m_prerollGate.beginEventUs};
        m_prerollGate.state = PrerollGateState::Cancelled;
        gateCancelled = true;

        const bool audioActive =
            m_audioPreroll.state == AudioPrerollState::Holding ||
            m_audioPreroll.state == AudioPrerollState::WindowFull ||
            m_audioPreroll.state == AudioPrerollState::Releasing;
        if (m_prerollGate.requireAudio && m_audioPreroll.sid == sid &&
            m_audioPreroll.gen == gen && audioActive) {
            m_audioPreroll.state = AudioPrerollState::Failed;
            m_audioPreroll.terminalReason = AudioPrerollTerminalReason::InternalError;
            m_audioPreroll.releaseRequested = false;
            audioLog = {m_audioPreroll.state,
                        m_audioPreroll.sid, m_audioPreroll.gen, m_audioPreroll.seq,
                        m_audioPreroll.targetUs, m_audioPreroll.commonStartUs,
                        m_audioPreroll.enforcementEnabled, m_audioPreroll.releaseRequested,
                        m_audioPreroll.terminalReason};
            audioFailed = true;
        }
        if (gateCancelled && m_prerollGate.requireAudio) needWake = true;
    }

    if (gateCancelled) {
        Logger::info(LogCategory::Vod,
            "AV_GATE_CANCELLED sid=%llu gen=%llu seq=%llu reason=%s audioReady=%d videoReady=%d",
            (unsigned long long)gateLog.sid, (unsigned long long)gateLog.gen,
            (unsigned long long)gateLog.seq, reason,
            (int)gateLog.audioReady, (int)gateLog.videoReady);
    }
    if (audioFailed) {
        Logger::info(LogCategory::Audio,
            "AUDIO_PREROLL_FAILED sid=%llu gen=%llu seq=%llu reason=%s state=%s",
            (unsigned long long)audioLog.sid, (unsigned long long)audioLog.gen,
            (unsigned long long)audioLog.seq,
            audioPrerollReasonName(audioLog.terminalReason),
            audioPrerollStateName(audioLog.state));
    }
    if (needWake) {
        m_audioTrackBuffer.signalControlChanged();
    }
    return gateCancelled;
}

void PlayerCore::reportAudioPrerollReady(SessionId sid, SeekGeneration gen, int64_t ptsUs) {
    enum class RResult { Accepted, AcceptedAndOpened, Ignored };
    RResult result = RResult::Ignored;
    const char* ignoredReason = nullptr;
    SeekPrerollSnapshot snap;
    uint64_t ignoredActiveSid = 0;
    uint64_t ignoredActiveGen = 0;
    PrerollGateState ignoredState = PrerollGateState::Inactive;

    {
        std::lock_guard<std::mutex> lk(m_prerollMutex);

        if (m_prerollGate.state == PrerollGateState::Inactive) {
            ignoredReason = "inactive";
            ignoredActiveSid = m_prerollGate.sid;
            ignoredActiveGen = m_prerollGate.gen;
            ignoredState = m_prerollGate.state;
        } else if (m_prerollGate.sid != sid || m_prerollGate.gen != gen) {
            ignoredReason = "identity_mismatch";
            ignoredActiveSid = m_prerollGate.sid;
            ignoredActiveGen = m_prerollGate.gen;
            ignoredState = m_prerollGate.state;
        } else if (m_prerollGate.state != PrerollGateState::Waiting) {
            ignoredReason = "terminal";
            ignoredState = m_prerollGate.state;
        } else if (!m_prerollGate.requireAudio) {
            ignoredReason = "not_required";
            ignoredState = m_prerollGate.state;
        } else if (m_prerollGate.audioReady) {
            ignoredReason = "duplicate";
            ignoredState = m_prerollGate.state;
        } else {
            // Accept
            m_prerollGate.audioReady = true;
            m_prerollGate.audioReadyPtsUs = ptsUs;
            m_prerollGate.audioReadyEventUs = diagSteadyNowUs();

            // Check if all required tracks are ready → Opened
            bool audioSatisfied = !m_prerollGate.requireAudio || m_prerollGate.audioReady;
            bool videoSatisfied = !m_prerollGate.requireVideo || m_prerollGate.videoReady;

            if (audioSatisfied && videoSatisfied) {
                m_prerollGate.state = PrerollGateState::Opened;
                if (m_prerollGate.requireAudio && m_prerollGate.requireVideo) {
                    m_prerollGate.commonStartUs = (std::max)(m_prerollGate.audioReadyPtsUs, m_prerollGate.videoReadyPtsUs);
                } else if (m_prerollGate.requireAudio) {
                    m_prerollGate.commonStartUs = m_prerollGate.audioReadyPtsUs;
                } else {
                    m_prerollGate.commonStartUs = m_prerollGate.videoReadyPtsUs;
                }
                result = RResult::AcceptedAndOpened;
            } else {
                result = RResult::Accepted;
            }

            snap = {m_prerollGate.sid, m_prerollGate.gen, m_prerollGate.seq, m_prerollGate.targetUs,
                    m_prerollGate.state,
                    m_prerollGate.requireAudio, m_prerollGate.requireVideo,
                    m_prerollGate.audioReady, m_prerollGate.audioReadyPtsUs, m_prerollGate.audioReadyEventUs,
                    m_prerollGate.videoReady, m_prerollGate.videoReadyPtsUs, m_prerollGate.videoReadyEventUs,
                    m_prerollGate.commonStartUs, m_prerollGate.beginEventUs};
        }
    }

    switch (result) {
    case RResult::Accepted:
        Logger::info(LogCategory::Audio,
            "AV_GATE_AUDIO_READY sid=%llu gen=%llu ptsUs=%lld eventUs=%lld",
            (unsigned long long)snap.sid, (unsigned long long)snap.gen,
            (long long)snap.audioReadyPtsUs, (long long)snap.audioReadyEventUs);
        break;
    case RResult::AcceptedAndOpened: {
        int64_t wallDeltaMs = (snap.audioReady && snap.videoReady)
            ? (snap.videoReadyEventUs - snap.audioReadyEventUs) / 1000 : 0;
        int64_t ptsDeltaUs = (snap.audioReady && snap.videoReady)
            ? snap.videoReadyPtsUs - snap.audioReadyPtsUs : 0;
        Logger::info(LogCategory::Audio,
            "AV_GATE_AUDIO_READY sid=%llu gen=%llu ptsUs=%lld eventUs=%lld",
            (unsigned long long)snap.sid, (unsigned long long)snap.gen,
            (long long)snap.audioReadyPtsUs, (long long)snap.audioReadyEventUs);
        Logger::info(LogCategory::Vod,
            "AV_GATE_OPENED sid=%llu gen=%llu seq=%llu targetUs=%lld audioPtsUs=%lld videoPtsUs=%lld commonStartUs=%lld wallDeltaMs=%lld",
            (unsigned long long)snap.sid, (unsigned long long)snap.gen, (unsigned long long)snap.seq,
            (long long)snap.targetUs, (long long)snap.audioReadyPtsUs, (long long)snap.videoReadyPtsUs,
            (long long)snap.commonStartUs, (long long)wallDeltaMs);
        // ── P0-1B-R0: Compressed headroom at Gate Open ──
        {
            auto trackStats = m_audioTrackBuffer.statistics();
            const std::uint64_t windowPushBytes = m_diagWindowPushBytes.load(std::memory_order_relaxed);
            const int windowCurrentBytes = m_diagWindowCurrentBytes.load(std::memory_order_relaxed);
            const std::uint64_t readyPushBytes = trackStats.pushBytes;
            std::uint64_t requiredBytes = 0;
            std::uint64_t projectedBytes = 0;
            int sufficient = 0;
            if (readyPushBytes >= windowPushBytes && windowPushBytes > 0) {
                requiredBytes = readyPushBytes - windowPushBytes;
                projectedBytes = static_cast<std::uint64_t>(windowCurrentBytes) + requiredBytes;
                sufficient = (projectedBytes <= static_cast<std::uint64_t>(kAudioPacketLimitBytes)) ? 1 : 0;
            }
            Logger::info(LogCategory::Audio,
                "AUDIO_PREROLL_COMPRESSED_HEADROOM sid=%llu gen=%llu seq=%llu "
                "windowPushBytes=%llu windowCurrentBytes=%d readyPushBytes=%llu "
                "requiredBytes=%llu projectedBytes=%llu marginBytes=%lld "
                "limitBytes=%d sufficient=%d",
                (unsigned long long)snap.sid, (unsigned long long)snap.gen, (unsigned long long)snap.seq,
                (unsigned long long)windowPushBytes, windowCurrentBytes, (unsigned long long)readyPushBytes,
                (unsigned long long)requiredBytes, (unsigned long long)projectedBytes,
                (long long)(static_cast<std::uint64_t>(kAudioPacketLimitBytes) - projectedBytes),
                kAudioPacketLimitBytes, sufficient);
        }
        // No SEEK_AUDIO_READY/SEEK_PREROLL_SNAPSHOT — merged into AV_GATE_AUDIO_READY + AV_GATE_OPENED
        break;
    }
    case RResult::Ignored: {
        static int diagIgnoreCount = 0;
        if (++diagIgnoreCount <= 5) {
            Logger::info(LogCategory::Audio,
                "AV_GATE_READY_IGNORED type=audio reportedSid=%llu reportedGen=%llu activeSid=%llu activeGen=%llu state=%d reason=%s",
                (unsigned long long)sid, (unsigned long long)gen,
                (unsigned long long)ignoredActiveSid, (unsigned long long)ignoredActiveGen,
                (int)ignoredState, ignoredReason);
        }
        break;
    }
    }
}

void PlayerCore::reportVideoPrerollReady(SessionId sid, SeekGeneration gen, int64_t ptsUs) {
    enum class RResult { Accepted, AcceptedAndOpened, Ignored };
    RResult result = RResult::Ignored;
    const char* ignoredReason = nullptr;
    SeekPrerollSnapshot snap;
    uint64_t ignoredActiveSid = 0;
    uint64_t ignoredActiveGen = 0;
    PrerollGateState ignoredState = PrerollGateState::Inactive;

    {
        std::lock_guard<std::mutex> lk(m_prerollMutex);

        if (m_prerollGate.state == PrerollGateState::Inactive) {
            ignoredReason = "inactive";
            ignoredActiveSid = m_prerollGate.sid;
            ignoredActiveGen = m_prerollGate.gen;
            ignoredState = m_prerollGate.state;
        } else if (m_prerollGate.sid != sid || m_prerollGate.gen != gen) {
            ignoredReason = "identity_mismatch";
            ignoredActiveSid = m_prerollGate.sid;
            ignoredActiveGen = m_prerollGate.gen;
            ignoredState = m_prerollGate.state;
        } else if (m_prerollGate.state != PrerollGateState::Waiting) {
            ignoredReason = "terminal";
            ignoredState = m_prerollGate.state;
        } else if (!m_prerollGate.requireVideo) {
            ignoredReason = "not_required";
            ignoredState = m_prerollGate.state;
        } else if (m_prerollGate.videoReady) {
            ignoredReason = "duplicate";
            ignoredState = m_prerollGate.state;
        } else {
            // Accept
            m_prerollGate.videoReady = true;
            m_prerollGate.videoReadyPtsUs = ptsUs;
            m_prerollGate.videoReadyEventUs = diagSteadyNowUs();

            // Check if all required tracks are ready → Opened
            bool audioSatisfied = !m_prerollGate.requireAudio || m_prerollGate.audioReady;
            bool videoSatisfied = !m_prerollGate.requireVideo || m_prerollGate.videoReady;

            if (audioSatisfied && videoSatisfied) {
                m_prerollGate.state = PrerollGateState::Opened;
                if (m_prerollGate.requireAudio && m_prerollGate.requireVideo) {
                    m_prerollGate.commonStartUs = (std::max)(m_prerollGate.audioReadyPtsUs, m_prerollGate.videoReadyPtsUs);
                } else if (m_prerollGate.requireAudio) {
                    m_prerollGate.commonStartUs = m_prerollGate.audioReadyPtsUs;
                } else {
                    m_prerollGate.commonStartUs = m_prerollGate.videoReadyPtsUs;
                }
                result = RResult::AcceptedAndOpened;
            } else {
                result = RResult::Accepted;
            }

            snap = {m_prerollGate.sid, m_prerollGate.gen, m_prerollGate.seq, m_prerollGate.targetUs,
                    m_prerollGate.state,
                    m_prerollGate.requireAudio, m_prerollGate.requireVideo,
                    m_prerollGate.audioReady, m_prerollGate.audioReadyPtsUs, m_prerollGate.audioReadyEventUs,
                    m_prerollGate.videoReady, m_prerollGate.videoReadyPtsUs, m_prerollGate.videoReadyEventUs,
                    m_prerollGate.commonStartUs, m_prerollGate.beginEventUs};
        }
    }

    switch (result) {
    case RResult::Accepted:
        Logger::info(LogCategory::Video,
            "AV_GATE_VIDEO_READY sid=%llu gen=%llu ptsUs=%lld eventUs=%lld",
            (unsigned long long)snap.sid, (unsigned long long)snap.gen,
            (long long)snap.videoReadyPtsUs, (long long)snap.videoReadyEventUs);
        break;
    case RResult::AcceptedAndOpened: {
        int64_t wallDeltaMs = (snap.audioReady && snap.videoReady)
            ? (snap.videoReadyEventUs - snap.audioReadyEventUs) / 1000 : 0;
        int64_t ptsDeltaUs = (snap.audioReady && snap.videoReady)
            ? snap.videoReadyPtsUs - snap.audioReadyPtsUs : 0;
        Logger::info(LogCategory::Video,
            "AV_GATE_VIDEO_READY sid=%llu gen=%llu ptsUs=%lld eventUs=%lld",
            (unsigned long long)snap.sid, (unsigned long long)snap.gen,
            (long long)snap.videoReadyPtsUs, (long long)snap.videoReadyEventUs);
        Logger::info(LogCategory::Vod,
            "AV_GATE_OPENED sid=%llu gen=%llu seq=%llu targetUs=%lld audioPtsUs=%lld videoPtsUs=%lld commonStartUs=%lld wallDeltaMs=%lld",
            (unsigned long long)snap.sid, (unsigned long long)snap.gen, (unsigned long long)snap.seq,
            (long long)snap.targetUs, (long long)snap.audioReadyPtsUs, (long long)snap.videoReadyPtsUs,
            (long long)snap.commonStartUs, (long long)wallDeltaMs);
        // ── P0-1B-R0: Compressed headroom at Gate Open ──
        {
            auto trackStats = m_audioTrackBuffer.statistics();
            const std::uint64_t windowPushBytes = m_diagWindowPushBytes.load(std::memory_order_relaxed);
            const int windowCurrentBytes = m_diagWindowCurrentBytes.load(std::memory_order_relaxed);
            const std::uint64_t readyPushBytes = trackStats.pushBytes;
            std::uint64_t requiredBytes = 0;
            std::uint64_t projectedBytes = 0;
            int sufficient = 0;
            if (readyPushBytes >= windowPushBytes && windowPushBytes > 0) {
                requiredBytes = readyPushBytes - windowPushBytes;
                projectedBytes = static_cast<std::uint64_t>(windowCurrentBytes) + requiredBytes;
                sufficient = (projectedBytes <= static_cast<std::uint64_t>(kAudioPacketLimitBytes)) ? 1 : 0;
            }
            Logger::info(LogCategory::Audio,
                "AUDIO_PREROLL_COMPRESSED_HEADROOM sid=%llu gen=%llu seq=%llu "
                "windowPushBytes=%llu windowCurrentBytes=%d readyPushBytes=%llu "
                "requiredBytes=%llu projectedBytes=%llu marginBytes=%lld "
                "limitBytes=%d sufficient=%d",
                (unsigned long long)snap.sid, (unsigned long long)snap.gen, (unsigned long long)snap.seq,
                (unsigned long long)windowPushBytes, windowCurrentBytes, (unsigned long long)readyPushBytes,
                (unsigned long long)requiredBytes, (unsigned long long)projectedBytes,
                (long long)(static_cast<std::uint64_t>(kAudioPacketLimitBytes) - projectedBytes),
                kAudioPacketLimitBytes, sufficient);
        }
        // No SEEK_VIDEO_READY/SEEK_PREROLL_SNAPSHOT — merged into AV_GATE_VIDEO_READY + AV_GATE_OPENED
        break;
    }
    case RResult::Ignored: {
        static int diagIgnoreCount = 0;
        if (++diagIgnoreCount <= 5) {
            Logger::info(LogCategory::Video,
                "AV_GATE_READY_IGNORED type=video reportedSid=%llu reportedGen=%llu activeSid=%llu activeGen=%llu state=%d reason=%s",
                (unsigned long long)sid, (unsigned long long)gen,
                (unsigned long long)ignoredActiveSid, (unsigned long long)ignoredActiveGen,
                (int)ignoredState, ignoredReason);
        }
        break;
    }
    }
}

// ── Unified Audio PCM Submission ─────────────────────────────
void PlayerCore::submitDecodedAudio(AudioPcmItem&& item) {
    // 2B-2B-1: direct passthrough — zero behavior change
    m_audioPcmQueue.push(std::move(item));
}

// ── Audio Preroll State Machine ──────────────────────────────

static const char* audioPrerollStateName(AudioPrerollState s) {
    switch (s) {
    case AudioPrerollState::Inactive:  return "Inactive";
    case AudioPrerollState::Holding:    return "Holding";
    case AudioPrerollState::WindowFull: return "WindowFull";
    case AudioPrerollState::Releasing:  return "Releasing";
    case AudioPrerollState::Released:  return "Released";
    case AudioPrerollState::Cancelled: return "Cancelled";
    case AudioPrerollState::Failed:    return "Failed";
    default: return "Unknown";
    }
}

static const char* audioPrerollReasonName(AudioPrerollTerminalReason r) {
    switch (r) {
    case AudioPrerollTerminalReason::None:             return "none";
    case AudioPrerollTerminalReason::Stop:             return "stop";
    case AudioPrerollTerminalReason::SessionChanged:   return "session_changed";
    case AudioPrerollTerminalReason::Superseded:       return "superseded";
    case AudioPrerollTerminalReason::Overflow:         return "overflow";
    case AudioPrerollTerminalReason::IdentityMismatch: return "identity_mismatch";
    case AudioPrerollTerminalReason::InternalError:    return "internal_error";
    default: return "unknown";
    }
}

void PlayerCore::initAudioPreroll(SessionId sid, SeekGeneration gen, uint64_t seq,
                                   int64_t targetUs, bool enforcementEnabled) {
    AudioPrerollSnapshot oldSnap;
    bool shouldLogOld = false;
    AudioPrerollSnapshot newSnap;

    {
        std::lock_guard<std::mutex> lk(m_audioPrerollMutex);

        // If old context is still Holding/Releasing, give it a terminal state
        if (m_audioPreroll.state == AudioPrerollState::Holding ||
            m_audioPreroll.state == AudioPrerollState::Releasing) {
            oldSnap = {AudioPrerollState::Cancelled,
                       m_audioPreroll.sid, m_audioPreroll.gen, m_audioPreroll.seq,
                       m_audioPreroll.targetUs, m_audioPreroll.commonStartUs,
                       m_audioPreroll.enforcementEnabled, m_audioPreroll.releaseRequested,
                       AudioPrerollTerminalReason::Superseded};
            m_audioPreroll.state = AudioPrerollState::Cancelled;
            m_audioPreroll.terminalReason = AudioPrerollTerminalReason::Superseded;
            shouldLogOld = true;
        }

        // Init new context
        m_audioPreroll.state = AudioPrerollState::Holding;
        m_audioPreroll.sid = sid;
        m_audioPreroll.gen = gen;
        m_audioPreroll.seq = seq;
        m_audioPreroll.targetUs = targetUs;
        m_audioPreroll.commonStartUs = AV_NOPTS_VALUE;
        m_audioPreroll.enforcementEnabled = enforcementEnabled;
        m_audioPreroll.releaseRequested = false;
        m_audioPreroll.terminalReason = AudioPrerollTerminalReason::None;

        newSnap = {m_audioPreroll.state,
                   m_audioPreroll.sid, m_audioPreroll.gen, m_audioPreroll.seq,
                   m_audioPreroll.targetUs, m_audioPreroll.commonStartUs,
                   m_audioPreroll.enforcementEnabled, m_audioPreroll.releaseRequested,
                   m_audioPreroll.terminalReason};
    }

    if (shouldLogOld) {
        Logger::info(LogCategory::Audio,
            "AUDIO_PREROLL_CANCEL sid=%llu gen=%llu seq=%llu reason=%s",
            (unsigned long long)oldSnap.sid, (unsigned long long)oldSnap.gen,
            (unsigned long long)oldSnap.seq,
            audioPrerollReasonName(oldSnap.terminalReason));
    }

    Logger::info(LogCategory::Audio,
        "AUDIO_PREROLL_INIT sid=%llu gen=%llu seq=%llu targetUs=%lld enforcement=%d state=%s",
        (unsigned long long)newSnap.sid, (unsigned long long)newSnap.gen,
        (unsigned long long)newSnap.seq, (long long)newSnap.targetUs,
        (int)newSnap.enforcementEnabled, audioPrerollStateName(newSnap.state));
}

PlayerCore::AudioPrerollSnapshot PlayerCore::audioPrerollSnapshot() const {
    std::lock_guard<std::mutex> lk(m_audioPrerollMutex);
    return {m_audioPreroll.state,
            m_audioPreroll.sid, m_audioPreroll.gen, m_audioPreroll.seq,
            m_audioPreroll.targetUs, m_audioPreroll.commonStartUs,
            m_audioPreroll.enforcementEnabled, m_audioPreroll.releaseRequested,
            m_audioPreroll.terminalReason};
}

PlayerCore::PrerollVideoReserveDecision PlayerCore::tryReservePrerollFirstVideo(
    SessionId sid, SeekGeneration gen, int64_t videoPtsUs) {

    PrerollVideoReserveDecision d;
    bool shouldLogReserved = false;
    bool shouldLogCancelled = false;
    bool logRequireAudio = false;
    SeekPrerollSnapshot gateCancelSnap;
    AudioPrerollSnapshot audioLog;
    uint64_t logSeq = 0;
    PrerollGateState logGateState = PrerollGateState::Inactive;

    {
        std::scoped_lock lock(m_prerollMutex, m_audioPrerollMutex);

        // 1. Gate identity
        if (m_prerollGate.sid != sid || m_prerollGate.gen != gen) {
            d.result = PrerollVideoReserveResult::CancelledOrStale; return d;
        }

        // 2. Gate state dispatch
        switch (m_prerollGate.state) {
        case PrerollGateState::Waiting:
            d.result = PrerollVideoReserveResult::Waiting; return d;
        case PrerollGateState::Opened:
            break; // proceed
        case PrerollGateState::Submitting:
            d.result = PrerollVideoReserveResult::AlreadySubmitting; return d;
        case PrerollGateState::Committed:
            d.result = PrerollVideoReserveResult::AlreadyCommitted; return d;
        case PrerollGateState::Bypassed:
            d.result = PrerollVideoReserveResult::Bypassed; return d;
        default:
            d.result = PrerollVideoReserveResult::CancelledOrStale; return d;
        }

        // 3. PTS
        if (videoPtsUs < m_prerollGate.commonStartUs) {
            d.result = PrerollVideoReserveResult::TooEarly; return d;
        }
        d.commonStartUs = m_prerollGate.commonStartUs;

        // 4. Audio preroll if required
        if (m_prerollGate.requireAudio) {
            if (m_audioPreroll.sid != sid || m_audioPreroll.gen != gen ||
                m_audioPreroll.state != AudioPrerollState::WindowFull) {
                // Audio unavailable → cancel the gate to prevent retry loops
                m_prerollGate.state = PrerollGateState::Cancelled;
                gateCancelSnap = {m_prerollGate.sid, m_prerollGate.gen, m_prerollGate.seq, m_prerollGate.targetUs,
                                  PrerollGateState::Cancelled,
                                  m_prerollGate.requireAudio, m_prerollGate.requireVideo,
                                  m_prerollGate.audioReady, m_prerollGate.audioReadyPtsUs, m_prerollGate.audioReadyEventUs,
                                  m_prerollGate.videoReady, m_prerollGate.videoReadyPtsUs, m_prerollGate.videoReadyEventUs,
                                  m_prerollGate.commonStartUs, m_prerollGate.beginEventUs};
                shouldLogCancelled = true;
                d.result = PrerollVideoReserveResult::AudioUnavailable; return d;
            }
        }

        // 5. Atomic transition
        logSeq = m_prerollGate.seq;
        m_prerollGate.state = PrerollGateState::Submitting;
        logGateState = m_prerollGate.state;
        if (m_prerollGate.requireAudio) {
            m_audioPreroll.state = AudioPrerollState::Releasing;
            m_audioPreroll.commonStartUs = d.commonStartUs;
            m_audioPreroll.releaseRequested = false;
            audioLog = {m_audioPreroll.state,
                        m_audioPreroll.sid, m_audioPreroll.gen, m_audioPreroll.seq,
                        m_audioPreroll.targetUs, m_audioPreroll.commonStartUs,
                        m_audioPreroll.enforcementEnabled, m_audioPreroll.releaseRequested,
                        m_audioPreroll.terminalReason};
        }
        d.result = PrerollVideoReserveResult::Reserved;
        shouldLogReserved = true;
        logRequireAudio = m_prerollGate.requireAudio;
    }

    if (shouldLogCancelled) {
        Logger::info(LogCategory::Vod,
            "AV_GATE_CANCELLED sid=%llu gen=%llu seq=%llu reason=audio_unavailable_during_reserve audioReady=%d videoReady=%d",
            (unsigned long long)gateCancelSnap.sid, (unsigned long long)gateCancelSnap.gen,
            (unsigned long long)gateCancelSnap.seq,
            (int)gateCancelSnap.audioReady, (int)gateCancelSnap.videoReady);
    }

    if (shouldLogReserved) {
        Logger::info(LogCategory::Video,
            "VIDEO_PREROLL_RESERVED sid=%llu gen=%llu seq=%llu commonStartUs=%lld gateState=%s",
            (unsigned long long)sid, (unsigned long long)gen,
            (unsigned long long)logSeq, (long long)d.commonStartUs,
            prerollGateStateName(logGateState));
        if (logRequireAudio) {
            Logger::info(LogCategory::Audio,
                "AUDIO_PREROLL_RELEASE_PREPARED sid=%llu gen=%llu seq=%llu commonStartUs=%lld state=%s",
                (unsigned long long)audioLog.sid, (unsigned long long)audioLog.gen,
                (unsigned long long)audioLog.seq, (long long)audioLog.commonStartUs,
                audioPrerollStateName(audioLog.state));
        }
    }

    return d;
}

bool PlayerCore::confirmPrerollFirstVideoSubmitted(SessionId sid, SeekGeneration gen) {
    AudioPrerollSnapshot audioLog;
    bool needAudio = false;
    bool succeeded = false;

    {
        std::scoped_lock lock(m_prerollMutex, m_audioPrerollMutex);

        // Validate Gate
        if (m_prerollGate.sid != sid || m_prerollGate.gen != gen) return false;
        if (m_prerollGate.state != PrerollGateState::Submitting) return false;
        needAudio = m_prerollGate.requireAudio;

        // Validate Audio if required
        if (needAudio) {
            if (m_audioPreroll.sid != sid || m_audioPreroll.gen != gen) return false;
            if (m_audioPreroll.state != AudioPrerollState::Releasing) return false;
        }

        // All valid → commit
        m_prerollGate.state = PrerollGateState::Committed;
        if (needAudio) {
            m_audioPreroll.releaseRequested = true;
            audioLog = {m_audioPreroll.state,
                        m_audioPreroll.sid, m_audioPreroll.gen, m_audioPreroll.seq,
                        m_audioPreroll.targetUs, m_audioPreroll.commonStartUs,
                        m_audioPreroll.enforcementEnabled, m_audioPreroll.releaseRequested,
                        m_audioPreroll.terminalReason};
        }
        succeeded = true;
    }

    if (succeeded) {
        Logger::info(LogCategory::Video,
            "VIDEO_PREROLL_COMMITTED sid=%llu gen=%llu seq=%llu gateState=%s",
            (unsigned long long)sid, (unsigned long long)gen,
            (unsigned long long)m_prerollGate.seq,
            prerollGateStateName(m_prerollGate.state));
        if (needAudio) {
            Logger::info(LogCategory::Audio,
                "AUDIO_PREROLL_RELEASE_REQUESTED sid=%llu gen=%llu seq=%llu state=%s",
                (unsigned long long)audioLog.sid, (unsigned long long)audioLog.gen,
                (unsigned long long)audioLog.seq,
                audioPrerollStateName(audioLog.state));
        }
    }

    // Wake audio decoder so it can observe releaseRequested
    // (outside all Core locks — only touches audioPacketQueue internal mutex)
    if (succeeded && needAudio) {
        m_audioTrackBuffer.signalControlChanged();
    }

    return succeeded;
}

bool PlayerCore::tryBypassAvPreroll(SessionId sid, SeekGeneration gen, uint64_t seq, const char* reason) {
    uint64_t logSid = 0, logGen = 0, logSeq = 0;
    int64_t logCommonStartUs = AV_NOPTS_VALUE;
    bool transitioned = false;

    {
        std::scoped_lock lock(m_prerollMutex, m_audioPrerollMutex);

        // Gate must be Waiting or Opened exactly (not Submitting/Committed/Byppassed/Cancelled)
        if (m_prerollGate.state != PrerollGateState::Waiting &&
            m_prerollGate.state != PrerollGateState::Opened) return false;
        if (m_prerollGate.sid != sid || m_prerollGate.gen != gen || m_prerollGate.seq != seq) return false;

        // Audio must be WindowFull
        if (m_audioPreroll.state != AudioPrerollState::WindowFull) return false;
        if (m_audioPreroll.sid != sid || m_audioPreroll.gen != gen || m_audioPreroll.seq != seq) return false;

        // commonStart: use existing Gate value if Opened, else max(target, audioReady)
        logCommonStartUs = (m_prerollGate.state == PrerollGateState::Opened)
            ? m_prerollGate.commonStartUs
            : (std::max)(m_prerollGate.targetUs, m_prerollGate.audioReadyPtsUs);

        m_prerollGate.state = PrerollGateState::Bypassed;
        m_audioPreroll.state = AudioPrerollState::Releasing;
        m_audioPreroll.commonStartUs = logCommonStartUs;
        m_audioPreroll.releaseRequested = true;

        logSid = sid; logGen = gen; logSeq = seq;
        transitioned = true;
    }

    if (transitioned) {
        Logger::warn(LogCategory::Vod,
            "AV_PREROLL_BYPASSED sid=%llu gen=%llu seq=%llu reason=%s commonStartUs=%lld",
            (unsigned long long)logSid, (unsigned long long)logGen, (unsigned long long)logSeq,
            reason, (long long)logCommonStartUs);
        m_audioTrackBuffer.signalControlChanged();
    }

    return transitioned;
}

bool PlayerCore::markAudioPrerollWindowFull(SessionId sid, SeekGeneration gen, uint64_t seq) {
    bool transitioned = false;
    uint64_t logSid = 0, logGen = 0, logSeq = 0;

    {
        std::lock_guard<std::mutex> lk(m_audioPrerollMutex);

        if (m_audioPreroll.state != AudioPrerollState::Holding) return false;
        if (m_audioPreroll.sid != sid || m_audioPreroll.gen != gen || m_audioPreroll.seq != seq) return false;

        m_audioPreroll.state = AudioPrerollState::WindowFull;
        logSid = sid; logGen = gen; logSeq = seq;
        transitioned = true;
    }

    if (transitioned) {
        Logger::info(LogCategory::Audio,
            "AUDIO_PREROLL_WINDOW_FULL sid=%llu gen=%llu seq=%llu state=%s",
            (unsigned long long)logSid, (unsigned long long)logGen, (unsigned long long)logSeq,
            audioPrerollStateName(m_audioPreroll.state));
    }
    return transitioned;
}

bool PlayerCore::markAudioPrerollReleased(SessionId sid, SeekGeneration gen, uint64_t seq) {
    std::lock_guard<std::mutex> lk(m_audioPrerollMutex);

    if (m_audioPreroll.state != AudioPrerollState::Releasing) return false;
    if (!m_audioPreroll.releaseRequested) return false;
    if (m_audioPreroll.sid != sid || m_audioPreroll.gen != gen || m_audioPreroll.seq != seq) return false;

    m_audioPreroll.state = AudioPrerollState::Released;
    m_audioPreroll.releaseRequested = false;

    Logger::info(LogCategory::Audio,
        "AUDIO_PREROLL_RELEASED sid=%llu gen=%llu seq=%llu state=%s",
        (unsigned long long)sid, (unsigned long long)gen, (unsigned long long)seq,
        audioPrerollStateName(m_audioPreroll.state));
    return true;
}

bool PlayerCore::cancelAudioPreroll(SessionId sid, SeekGeneration gen,
                                     AudioPrerollTerminalReason reason) {
    AudioPrerollSnapshot snap;
    bool shouldLog = false;

    {
        std::lock_guard<std::mutex> lk(m_audioPrerollMutex);

        if (m_audioPreroll.state != AudioPrerollState::Holding &&
            m_audioPreroll.state != AudioPrerollState::WindowFull &&
            m_audioPreroll.state != AudioPrerollState::Releasing) return false;
        if (m_audioPreroll.sid != sid || m_audioPreroll.gen != gen) return false;

        m_audioPreroll.state = AudioPrerollState::Cancelled;
        m_audioPreroll.terminalReason = reason;

        snap = {m_audioPreroll.state,
                m_audioPreroll.sid, m_audioPreroll.gen, m_audioPreroll.seq,
                m_audioPreroll.targetUs, m_audioPreroll.commonStartUs,
                m_audioPreroll.enforcementEnabled, m_audioPreroll.releaseRequested,
                m_audioPreroll.terminalReason};
        shouldLog = true;
    }

    if (shouldLog) {
        Logger::info(LogCategory::Audio,
            "AUDIO_PREROLL_CANCEL sid=%llu gen=%llu seq=%llu reason=%s state=%s",
            (unsigned long long)snap.sid, (unsigned long long)snap.gen,
            (unsigned long long)snap.seq,
            audioPrerollReasonName(snap.terminalReason),
            audioPrerollStateName(snap.state));
    }
    return true;
}

bool PlayerCore::failAudioPreroll(SessionId sid, SeekGeneration gen,
                                   AudioPrerollTerminalReason reason) {
    // ── Atomic cross-state-machine failure ──
    // Simultaneously locks both the Audio Preroll and AV Gate to prevent
    // a race where AV Gate opens between Audio failure and Gate cancellation.
    AudioPrerollSnapshot audioLog;
    SeekPrerollSnapshot gateLog;
    bool audioFailed = false;
    bool gateCancelled = false;

    {
        std::scoped_lock lock(m_audioPrerollMutex, m_prerollMutex);

        // 1. Validate Audio Preroll identity and legal state
        if (m_audioPreroll.sid != sid || m_audioPreroll.gen != gen) return false;
        if (m_audioPreroll.state != AudioPrerollState::Holding &&
            m_audioPreroll.state != AudioPrerollState::WindowFull &&
            m_audioPreroll.state != AudioPrerollState::Releasing) return false;

        // 2. Audio transaction → Failed
        m_audioPreroll.state = AudioPrerollState::Failed;
        m_audioPreroll.terminalReason = reason;
        audioLog = {m_audioPreroll.state,
                    m_audioPreroll.sid, m_audioPreroll.gen, m_audioPreroll.seq,
                    m_audioPreroll.targetUs, m_audioPreroll.commonStartUs,
                    m_audioPreroll.enforcementEnabled, m_audioPreroll.releaseRequested,
                    m_audioPreroll.terminalReason};
        audioFailed = true;

        // 3. Same critical section: cancel AV Gate if identity matches and cancellable
        //    Waiting / Opened / Submitting → Cancelled
        //    Inactive / Committed / already Cancelled → no-op
        if (m_prerollGate.sid == sid && m_prerollGate.gen == gen &&
            isCancellablePrerollGateState(m_prerollGate.state)) {
            gateLog = {m_prerollGate.sid, m_prerollGate.gen, m_prerollGate.seq, m_prerollGate.targetUs,
                       PrerollGateState::Cancelled,
                       m_prerollGate.requireAudio, m_prerollGate.requireVideo,
                       m_prerollGate.audioReady, m_prerollGate.audioReadyPtsUs, m_prerollGate.audioReadyEventUs,
                       m_prerollGate.videoReady, m_prerollGate.videoReadyPtsUs, m_prerollGate.videoReadyEventUs,
                       m_prerollGate.commonStartUs, m_prerollGate.beginEventUs};
            m_prerollGate.state = PrerollGateState::Cancelled;
            gateCancelled = true;
        }
    }

    // All logging outside locks
    if (audioFailed) {
        Logger::info(LogCategory::Audio,
            "AUDIO_PREROLL_FAILED sid=%llu gen=%llu seq=%llu reason=%s state=%s",
            (unsigned long long)audioLog.sid, (unsigned long long)audioLog.gen,
            (unsigned long long)audioLog.seq,
            audioPrerollReasonName(audioLog.terminalReason),
            audioPrerollStateName(audioLog.state));
    }

    if (gateCancelled) {
        Logger::info(LogCategory::Vod,
            "AV_GATE_CANCELLED sid=%llu gen=%llu seq=%llu reason=audio_preroll_failed audioReady=%d videoReady=%d",
            (unsigned long long)gateLog.sid, (unsigned long long)gateLog.gen,
            (unsigned long long)gateLog.seq,
            (int)gateLog.audioReady, (int)gateLog.videoReady);
    }

    return audioFailed;
}

bool PlayerCore::cancelActiveAudioPreroll(AudioPrerollTerminalReason reason) {
    SessionId activeSid = 0;
    SeekGeneration activeGen = 0;

    {
        std::lock_guard<std::mutex> lk(m_audioPrerollMutex);
        if (m_audioPreroll.state != AudioPrerollState::Holding &&
            m_audioPreroll.state != AudioPrerollState::WindowFull &&
            m_audioPreroll.state != AudioPrerollState::Releasing) return false;
        activeSid = m_audioPreroll.sid;
        activeGen = m_audioPreroll.gen;
    }

    return cancelAudioPreroll(activeSid, activeGen, reason);
}

// ── Seek State Reset ─────────────────────────────────────────
// Caller MUST hold m_lifecycleMutex. This acquires m_seekMutex internally.
void PlayerCore::resetSeekStateForNewSession(SessionId sid) {
    cancelPrerollGate("session_changed");
    cancelActiveAudioPreroll(AudioPrerollTerminalReason::SessionChanged);
    // Hard reset: unconditionally clear any residual terminal state (Released/Committed/etc.)
    {
        std::lock_guard<std::mutex> lkGate(m_prerollMutex);
        m_prerollGate = {};
        m_prerollGate.state = PrerollGateState::Inactive;
    }
    {
        std::lock_guard<std::mutex> lkAudio(m_audioPrerollMutex);
        m_audioPreroll = {};
        m_audioPreroll.state = AudioPrerollState::Inactive;
    }
    // Reset diagnostic window snapshot
    m_diagWindowPushBytes.store(0, std::memory_order_relaxed);
    m_diagWindowCurrentBytes.store(0, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lkSeek(m_seekMutex);

    uint64_t oldGen = m_seekGeneration.exchange(0, std::memory_order_acq_rel);
    int targetsCleared = 0;
    for (auto& rec : m_seekTargetHistory) {
        if (rec.generation != 0) { rec = {}; ++targetsCleared; }
    }
    int pendingCleared = m_pendingSeek.has_value() ? 1 : 0;
    int executingCleared = m_executingSeek.has_value() ? 1 : 0;
    m_pendingSeek.reset();
    m_executingSeek.reset();
    m_deferredSeek.reset();

    Logger::info(LogCategory::Vod,
        "CORE_SESSION_RESET sid=%llu oldGen=%llu newGen=0 targetsCleared=%d pendingCleared=%d executingCleared=%d",
        (unsigned long long)sid, (unsigned long long)oldGen, targetsCleared, pendingCleared, executingCleared);
}

// ── Seek Target History ──────────────────────────────────────
void PlayerCore::publishSeekTarget(SessionId sid, SeekGeneration generation, int64_t targetUs) {
    std::lock_guard<std::mutex> lk(m_seekMutex);
    m_seekTargetHistory[generation % kSeekTargetHistorySize] = {sid, generation, targetUs};
}

bool PlayerCore::seekTargetFor(SessionId sid, SeekGeneration generation, int64_t& targetUs) const {
    std::lock_guard<std::mutex> lk(m_seekMutex);
    const auto& rec = m_seekTargetHistory[generation % kSeekTargetHistorySize];
    if (rec.sessionId != sid || rec.generation != generation) return false;
    targetUs = rec.targetUs;
    return true;
}

// ── Seek ─────────────────────────────────────────────────────
SeekSubmitResult PlayerCore::submitSeek(uint64_t sid, int64_t targetUs) {
    SeekSubmitResult r; r.targetUs = targetUs;
    std::lock_guard<std::mutex> lkLifecycle(m_lifecycleMutex);
    if (m_state != PlayerState::Active || m_sessionId != sid) { r.status = SeekSubmitStatus::SessionMismatch;
        Logger::info(LogCategory::Vod, "CORE_SEEK_SUBMIT accepted=0 reason=session_mismatch sid=%llu\n", (unsigned long long)sid);
        return r; }
    std::lock_guard<std::mutex> lkSeek(m_seekMutex);

    // Latest Wins: coalesce when busy
    if (m_pendingSeek && !m_executingSeek) {
        uint64_t oldSeq = m_pendingSeek->requestSequence;
        int64_t  oldTarget = m_pendingSeek->targetUs;
        m_pendingSeek->targetUs = targetUs;
        m_pendingSeek->requestSequence = m_nextSeekSeq++;
        r.status = SeekSubmitStatus::Accepted;
        r.requestSequence = m_pendingSeek->requestSequence;
        Logger::info(LogCategory::Vod, "CORE_SEEK_COALESCE phase=pending oldSeq=%llu oldTarget=%lld newSeq=%llu newTarget=%lld\n",
            (unsigned long long)oldSeq, (long long)oldTarget, (unsigned long long)r.requestSequence, (long long)targetUs);
        return r;
    }

    if (m_executingSeek) {
        // Defer: save latest request, let completeSeekExecution promote it
        SeekRequest deferred; deferred.sessionId = sid; deferred.targetUs = targetUs;
        deferred.requestSequence = m_nextSeekSeq++;
        uint64_t oldDefSeq = m_deferredSeek ? m_deferredSeek->requestSequence : 0;
        int64_t oldDefTarget = m_deferredSeek ? m_deferredSeek->targetUs : 0;
        m_deferredSeek = deferred;
        r.status = SeekSubmitStatus::Accepted;
        r.requestSequence = deferred.requestSequence;
        Logger::info(LogCategory::Vod,
            "CORE_SEEK_COALESCE phase=executing sid=%llu execSeq=%llu execTarget=%lld oldDefSeq=%llu oldDefTarget=%lld newSeq=%llu newTarget=%lld\n",
            (unsigned long long)sid, (unsigned long long)m_executingSeek->requestSequence, (long long)m_executingSeek->targetUs,
            (unsigned long long)oldDefSeq, (long long)oldDefTarget,
            (unsigned long long)r.requestSequence, (long long)targetUs);
        return r;
    }

    r.status = SeekSubmitStatus::Accepted;
    r.requestSequence = m_nextSeekSeq++;
    SeekRequest req; req.sessionId = sid; req.requestSequence = r.requestSequence; req.targetUs = targetUs;
    m_pendingSeek = req;
    // transitionActive deferred to CORE_SEEK_TAKE (Demux takes ownership)
    // Wake Demux from packet queue backpressure (Submit phase: PacketQueues only)
    m_videoTrackBuffer.signalSeekRequested();
    m_audioTrackBuffer.signalSeekRequested();
    if (m_ioInterruptContext) {
        m_ioInterruptContext->seekInterruptRequested.store(true, std::memory_order_release);
        Logger::info(LogCategory::Vod, "SEEK_WAKE_PUBLISH sid=%llu seq=%llu\n",
            (unsigned long long)sid, (unsigned long long)r.requestSequence);
    }
    Logger::info(LogCategory::Vod, "CORE_SEEK_SUBMIT accepted=1 sid=%llu seq=%llu target=%lld\n",
        (unsigned long long)sid, (unsigned long long)r.requestSequence, (long long)targetUs);
    return r;
}

bool PlayerCore::takePendingSeekForExecution(uint64_t sid, SeekRequest& out) {
    std::lock_guard<std::mutex> lk(m_seekMutex);
    if (!m_pendingSeek || m_pendingSeek->sessionId != sid || m_executingSeek) return false;
    m_executingSeek = std::move(m_pendingSeek); m_pendingSeek.reset();
    m_seekTransitionActive.store(true, std::memory_order_release);
    out = *m_executingSeek;
    Logger::info(LogCategory::Vod, "CORE_SEEK_TAKE sid=%llu seq=%llu target=%lld\n",
        (unsigned long long)sid, (unsigned long long)out.requestSequence, (long long)out.targetUs);
    return true;
}

SeekExecutionResult PlayerCore::executeSeekTransaction(const SeekRequest& request, ISeekExecutionHooks* hooks) {
    SeekExecutionResult r; r.sessionId = request.sessionId; r.requestSequence = request.requestSequence; r.targetUs = request.targetUs;
    Logger::info(LogCategory::Vod, "CORE_SEEK_TX_BEGIN sid=%llu seq=%llu target=%lld\n",
        (unsigned long long)request.sessionId, (unsigned long long)request.requestSequence, (long long)request.targetUs);

    // ── Diagnostics: per-phase timing (safe all paths) ──
    int64_t safePointMs = 0, avSeekMs = 0, queueResetMs = 0, codecFlushMs = 0, audioResetMs = 0;
    auto totalBegin = std::chrono::steady_clock::now();
    auto emitTiming = [&]() {
        int64_t totalMs = diagDurationMs(totalBegin, std::chrono::steady_clock::now());
        Logger::info(LogCategory::Vod,
            "CORE_SEEK_TIMING sid=%llu seq=%llu target=%lld safe=%lld avSeek=%lld queue=%lld flush=%lld audio=%lld total=%lld ret=%d ok=%d aborted=%d",
            (unsigned long long)request.sessionId, (unsigned long long)request.requestSequence, (long long)request.targetUs,
            (long long)safePointMs, (long long)avSeekMs, (long long)queueResetMs, (long long)codecFlushMs, (long long)audioResetMs, (long long)totalMs,
            r.ffmpegRet, (int)r.succeeded, (int)r.aborted);
        auto checkSlow = [&](const char* phase, int64_t durMs) {
            if (durMs > 50) Logger::warn(LogCategory::Vod,
                "CORE_SEEK_SLOW_PHASE sid=%llu seq=%llu phase=%s duration=%lld",
                (unsigned long long)request.sessionId, (unsigned long long)request.requestSequence, phase, (long long)durMs);
        };
        checkSlow("safePoint", safePointMs); checkSlow("avSeek", avSeekMs);
        checkSlow("queueReset", queueResetMs); checkSlow("codecFlush", codecFlushMs);
        checkSlow("audioReset", audioResetMs);
    };

    // ── Pre-condition: capture media capabilities before any seek side effect ──
    if (!m_demuxTask) {
        Logger::error(LogCategory::Vod,
            "AV_GATE_INTERNAL_ERROR reason=demux_task_null sid=%llu seq=%llu\n",
            (unsigned long long)request.sessionId, (unsigned long long)request.requestSequence);
        r.aborted = true; r.succeeded = false;
        return r;
    }
    const bool needAudio = m_demuxTask->config.audioStreamIndex >= 0;
    const bool needVideo = m_demuxTask->config.videoStreamIndex >= 0;
    if (!needAudio && !needVideo) {
        Logger::error(LogCategory::Vod,
            "AV_GATE_INTERNAL_ERROR reason=no_media_stream sid=%llu seq=%llu\n",
            (unsigned long long)request.sessionId, (unsigned long long)request.requestSequence);
        r.aborted = true; r.succeeded = false;
        return r;
    }

    // Phase 1: Enter seek state
    auto t0 = std::chrono::steady_clock::now();
    hooks->setSeekFlushing(true);
    // Wake blocked decoders so they enter SafePoint check
    m_videoTrackBuffer.signalSeekRequested();
    m_audioTrackBuffer.signalSeekRequested();
    m_videoFrameQueue.signalSeekRequested();
    m_audioPcmQueue.abort();  // PCM queue only has abort (no seek wake)
    if (!hooks->enterSeekSafePoint(request)) { r.aborted = true; safePointMs = diagDurationMs(t0, std::chrono::steady_clock::now()); emitTiming(); goto done; }
    safePointMs = diagDurationMs(t0, std::chrono::steady_clock::now());

    // Phase 2: Execute FFmpeg seek
    {
        std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Active || m_sessionId != request.sessionId) {
            Logger::info(LogCategory::Vod, "CORE_SEEK_ABORT_SESSION sid=%llu seq=%llu state=%d\n",
                (unsigned long long)request.sessionId, (unsigned long long)request.requestSequence, (int)m_state);
            r.aborted = true; r.succeeded = false;
            avSeekMs = 0; emitTiming(); goto done;
        }
    }
    // Clear seek wake before calling avformat_seek_file (don't interrupt ourselves)
    if (m_ioInterruptContext) {
        m_ioInterruptContext->seekInterruptRequested.store(false, std::memory_order_release);
        m_ioInterruptContext->phase.store(IOPhase::Seek, std::memory_order_release);
    }
    m_diagDemuxPhase.store(DemuxDiagPhase::ExecutingSeek, std::memory_order_relaxed);
    t0 = std::chrono::steady_clock::now();
    r.ffmpegRet = avformat_seek_file(m_formatCtx.get(), -1, INT64_MIN, request.targetUs, INT64_MAX, AVSEEK_FLAG_BACKWARD);
    if (m_ioInterruptContext) {
        m_ioInterruptContext->phase.store(IOPhase::Idle, std::memory_order_release);
    }
    avSeekMs = diagDurationMs(t0, std::chrono::steady_clock::now());
    r.succeeded = (r.ffmpegRet >= 0);

    if (r.succeeded) {
        // Phase 3: Success — create preroll gate BEFORE publishing new generation
        uint64_t oldGen = m_seekGeneration.load(std::memory_order_acquire);
        uint64_t newGen = oldGen + 1;
        // Create gate first (so decoders see gate on gen transition)
        initPrerollGate(request.sessionId, newGen, request.requestSequence, request.targetUs,
                        needAudio, needVideo);
        // Init audio preroll context before generation publish
        // 2C: enforcement controlled by env var — default disabled, test mode opt-in
        {
            const bool effectiveEnforcement =
                m_avPrerollConfiguredEnabled && needAudio && needVideo;
            initAudioPreroll(request.sessionId, newGen, request.requestSequence, request.targetUs,
                             effectiveEnforcement);
        }
        // Then publish generation
        m_seekGeneration.store(newGen, std::memory_order_release);
        Logger::info(LogCategory::Vod, "CORE_SEEK_GEN_PUBLISH sid=%llu seq=%llu oldGen=%llu newGen=%llu\n",
            (unsigned long long)request.sessionId, (unsigned long long)request.requestSequence,
            (unsigned long long)oldGen, (unsigned long long)newGen);
        // Seek timeline diag token
        m_diagSeekToken = {request.sessionId, newGen, request.requestSequence, request.targetUs,
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()};
        m_diagTokenValid.store(true, std::memory_order_release);
        Logger::info(LogCategory::Vod,
            "SEEK_AV_TIMELINE_BEGIN sid=%llu gen=%llu seq=%llu targetUs=%lld t0Us=%lld source=http",
            (unsigned long long)request.sessionId, (unsigned long long)newGen,
            (unsigned long long)request.requestSequence, (long long)request.targetUs, (long long)m_diagSeekToken.t0Us);
        publishSeekTarget(request.sessionId, newGen, request.targetUs);

        t0 = std::chrono::steady_clock::now();
        if (!clearPlaybackQueuesForSuccessfulSeek(request.sessionId, newGen)) {
            r.succeeded = false; r.aborted = true; queueResetMs = diagDurationMs(t0, std::chrono::steady_clock::now()); emitTiming(); goto done;
        }
        queueResetMs = diagDurationMs(t0, std::chrono::steady_clock::now());

        t0 = std::chrono::steady_clock::now();
        hooks->flushVideoCodec(request);
        hooks->flushAudioCodec(request);
        codecFlushMs = diagDurationMs(t0, std::chrono::steady_clock::now());

        t0 = std::chrono::steady_clock::now();
        hooks->resetAudioClockUs(request.targetUs);
        hooks->setAudioClipTargetUs(request.targetUs);
        audioResetMs = diagDurationMs(t0, std::chrono::steady_clock::now());
    }

    emitTiming();

done:
    hooks->leaveSeekSafePoint(request);
    hooks->setSeekFlushing(false);
    m_seekTransitionActive.store(false, std::memory_order_release);
    Logger::info(LogCategory::Vod, "CORE_SEEK_TX_END sid=%llu seq=%llu ok=%d ret=%d\n",
        (unsigned long long)request.sessionId, (unsigned long long)request.requestSequence, (int)r.succeeded, r.ffmpegRet);
    completeSeekExecution(request.sessionId, request.requestSequence, r.succeeded, r.aborted);
    return r;
}

bool PlayerCore::completeSeekExecution(uint64_t sid, uint64_t seq, bool succeeded, bool aborted) {
    std::lock_guard<std::mutex> lk(m_seekMutex);
    if (!m_executingSeek || m_executingSeek->sessionId != sid || m_executingSeek->requestSequence != seq) {
        Logger::info(LogCategory::Vod, "CORE_SEEK_COMPLETE accepted=0 seq=%llu\n", (unsigned long long)seq);
        return false;
    }
    m_executingSeek.reset();

    // Promote deferred seek to pending (Latest Wins), only if session still active
    if (m_deferredSeek) {
        if (m_state == PlayerState::Active && m_sessionId == m_deferredSeek->sessionId) {
            m_pendingSeek = m_deferredSeek;
            m_deferredSeek.reset();
            // transitionActive deferred to CORE_SEEK_TAKE — wake Demux now
            if (m_ioInterruptContext) {
                m_ioInterruptContext->seekInterruptRequested.store(true, std::memory_order_release);
            }
            m_videoTrackBuffer.signalSeekRequested();
            m_audioTrackBuffer.signalSeekRequested();
            Logger::info(LogCategory::Vod, "CORE_SEEK_DEFERRED_PROMOTE seq=%llu target=%lld\n",
                (unsigned long long)m_pendingSeek->requestSequence, (long long)m_pendingSeek->targetUs);
        } else {
            Logger::info(LogCategory::Vod, "CORE_SEEK_DEFERRED_DROP state=%d sid=%llu deferredSid=%llu\n",
                (int)m_state, (unsigned long long)m_sessionId, (unsigned long long)m_deferredSeek->sessionId);
            m_deferredSeek.reset();
        }
    }

    Logger::info(LogCategory::Vod, "CORE_SEEK_COMPLETE accepted=1 sid=%llu seq=%llu ok=%d\n",
        (unsigned long long)sid, (unsigned long long)seq, (int)succeeded);
    return true;
}

// ── Demux Thread ─────────────────────────────────────────────
bool PlayerCore::startDemux(uint64_t sid, const DemuxSessionConfig& config, DemuxCallbacks callbacks) {
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_state != PlayerState::Active || m_sessionId != sid || m_demuxTask || !m_formatCtx) return false;
        if (config.videoStreamIndex < 0 && config.audioStreamIndex < 0) return false;
        m_demuxTask = std::make_unique<DemuxTask>();
        m_demuxTask->sessionId = sid;
        m_demuxTask->config = config;
        m_demuxTask->callbacks = std::move(callbacks);
    }
    m_activeAudioStreamIndex.store(config.audioStreamIndex, std::memory_order_release);
    DemuxTask* taskPtr = m_demuxTask.get();
    try {
        taskPtr->thread = std::thread(&PlayerCore::demuxThreadMain, this, taskPtr);
    } catch (const std::system_error&) {
        std::lock_guard<std::mutex> lock(m_lifecycleMutex); m_demuxTask.reset();
        return false;
    }
    return true;
}

bool PlayerCore::requestDemuxStop(uint64_t stoppedSid) {
    std::lock_guard<std::mutex> lock(m_lifecycleMutex);
    if (!m_demuxTask || m_demuxTask->sessionId != stoppedSid) return false;
    m_demuxTask->abortRequested.store(true, std::memory_order_release);
    return true;
}

bool PlayerCore::joinDemux(uint64_t stoppedSid) {
    Logger::info(LogCategory::Vod, "DEMUX_JOIN_BEGIN sid=%llu\n", (unsigned long long)stoppedSid);
    std::unique_ptr<DemuxTask> task;
    { std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (!m_demuxTask || m_demuxTask->sessionId != stoppedSid) return false;
        task = std::move(m_demuxTask);
    }
    if (task->thread.joinable()) task->thread.join();
    Logger::info(LogCategory::Vod, "DEMUX_JOIN_END sid=%llu\n", (unsigned long long)stoppedSid);
    return true;
}

uint64_t PlayerCore::currentSeekGeneration() const { return m_seekGeneration.load(std::memory_order_acquire); }
bool PlayerCore::seekTransitionActive() const { return m_seekTransitionActive.load(std::memory_order_acquire); }
bool PlayerCore::avPrerollEnabled() const { return m_avPrerollConfiguredEnabled; }

void PlayerCore::diagSetVirtualWindowSnapshot(std::uint64_t pushBytes, int currentBytes) {
    m_diagWindowPushBytes.store(pushBytes, std::memory_order_relaxed);
    m_diagWindowCurrentBytes.store(currentBytes, std::memory_order_relaxed);
}

bool PlayerCore::isAvPrerollActiveFor(SessionId sid, SeekGeneration gen) const {
    if (!m_avPrerollConfiguredEnabled) return false;
    std::lock_guard<std::mutex> lk(m_audioPrerollMutex);
    if (!m_audioPreroll.enforcementEnabled ||
        m_audioPreroll.sid != sid ||
        m_audioPreroll.gen != gen) return false;
    return m_audioPreroll.state == AudioPrerollState::Holding ||
           m_audioPreroll.state == AudioPrerollState::WindowFull ||
           m_audioPreroll.state == AudioPrerollState::Releasing;
}

bool PlayerCore::hasJoinableDemuxThread() const {
    std::lock_guard<std::mutex> lock(m_lifecycleMutex);
    return m_demuxTask && m_demuxTask->thread.joinable();
}

void PlayerCore::demuxThreadMain(DemuxTask* task) {
    AVFormatContext* fmtCtx = m_formatCtx.get();
    if (!fmtCtx || !task) return;

    int videoIdx = task->config.videoStreamIndex;
    uint64_t sid = task->sessionId;

    AVPacket* packet = av_packet_alloc();
    bool eofSent = false;
    int consecutiveReadErrors = 0;
    int64_t firstErrorUs = 0, lastErrorLogUs = 0;

    // ── M2: BufferController diagnostic state (per-Demux-thread, not static) ──
    const TrackBufferLimits kBufferLimits{kAudioPacketLimitBytes, kVideoPacketLimitBytes, kBufferSoftFullPermille};
    int64_t diagLastBufferCtlUs = 0;
    std::uint32_t diagLastBufferFlags = 0;

    // ── Diagnostics: QUEUE_STALL ──
    uint64_t diagStallGen = 0;
    int64_t diagStallWindowEndUs = 0;
    int diagVideoBpStalls = 0, diagAudioBpStalls = 0;

    // Stall watchdog state
    int64_t diagPendingSinceUs = 0;
    int diagStallDumpCount = 0;
    int diagPendObsCount = 0;

    // ── P0: Demux pipeline profile (diagnostic only, no behavior change) ──
    constexpr int64_t kDemuxProfileDumpIntervalUs = 2'000'000;
    struct DemuxPipelineProfile {
        int64_t readCalls{0}, readPackets{0}, readEagain{0}, readEof{0}, readInterrupted{0}, readErrors{0};
        int64_t readTotalUs{0}, readMaxUs{0};
        int64_t videoPush{0}, videoPushTotalUs{0};
        int64_t videoWaitCalls{0}, videoBlocked{0}, videoWaitTotalUs{0}, videoWaitMaxUs{0};
        int64_t audioPush{0}, audioPushTotalUs{0};
        int64_t audioWaitCalls{0}, audioBlocked{0}, audioWaitTotalUs{0}, audioWaitMaxUs{0};
        int64_t lastDumpUs{0};

        void reset(int64_t nowUs) { *this = DemuxPipelineProfile{}; lastDumpUs = nowUs; }
    } dmxProfile;

    auto dmxProfileEmit = [&](int64_t nowUs, int audioQBytes, int audioQPkts, int videoQBytes, int videoQPkts) {
        const int64_t windowUs = nowUs - dmxProfile.lastDumpUs;
        if (windowUs <= 0) return;
        Logger::info(LogCategory::Vod,
            "DEMUX_PIPELINE_PROFILE windowMs=%lld "
            "readCalls=%lld readPackets=%lld readEagain=%lld readEof=%lld readInterrupted=%lld readErrors=%lld "
            "readAvgUs=%.1f readMaxUs=%lld "
            "videoPush=%lld videoPushAvgUs=%.1f "
            "videoWaitCalls=%lld videoBlocked=%lld videoWaitAvgUs=%.1f videoWaitMaxUs=%lld "
            "audioPush=%lld audioPushAvgUs=%.1f "
            "audioWaitCalls=%lld audioBlocked=%lld audioWaitAvgUs=%.1f audioWaitMaxUs=%lld "
            "audioQBytes=%d audioQPkts=%d videoQBytes=%d videoQPkts=%d",
            (long long)(windowUs / 1000),
            (long long)dmxProfile.readCalls, (long long)dmxProfile.readPackets,
            (long long)dmxProfile.readEagain, (long long)dmxProfile.readEof,
            (long long)dmxProfile.readInterrupted, (long long)dmxProfile.readErrors,
            dmxProfile.readCalls > 0 ? (double)dmxProfile.readTotalUs / dmxProfile.readCalls : -1.0,
            (long long)dmxProfile.readMaxUs,
            (long long)dmxProfile.videoPush,
            dmxProfile.videoPush > 0 ? (double)dmxProfile.videoPushTotalUs / dmxProfile.videoPush : -1.0,
            (long long)dmxProfile.videoWaitCalls, (long long)dmxProfile.videoBlocked,
            dmxProfile.videoWaitCalls > 0 ? (double)dmxProfile.videoWaitTotalUs / dmxProfile.videoWaitCalls : -1.0,
            (long long)dmxProfile.videoWaitMaxUs,
            (long long)dmxProfile.audioPush,
            dmxProfile.audioPush > 0 ? (double)dmxProfile.audioPushTotalUs / dmxProfile.audioPush : -1.0,
            (long long)dmxProfile.audioWaitCalls, (long long)dmxProfile.audioBlocked,
            dmxProfile.audioWaitCalls > 0 ? (double)dmxProfile.audioWaitTotalUs / dmxProfile.audioWaitCalls : -1.0,
            (long long)dmxProfile.audioWaitMaxUs,
            audioQBytes, audioQPkts, videoQBytes, videoQPkts);
        dmxProfile.reset(nowUs);
    };

    while (!task->abortRequested.load(std::memory_order_acquire) && m_state == PlayerState::Active) {
        m_diagDemuxPhase.store(DemuxDiagPhase::LoopTop, std::memory_order_relaxed);

        // ── Pending observed: why isn't it being taken? ──
        {
            bool hasPending = false; bool hasExecuting = false; bool isPaused = m_paused.load();
            { std::lock_guard<std::mutex> lk(m_seekMutex);
                hasPending = m_pendingSeek.has_value(); hasExecuting = m_executingSeek.has_value(); }
            if (hasPending && !isPaused && !hasExecuting) {
                if (diagPendObsCount++ < 3) {
                    uint64_t ps = 0; int64_t pt = 0;
                    { std::lock_guard<std::mutex> lk(m_seekMutex);
                        if (m_pendingSeek) { ps = m_pendingSeek->requestSequence; pt = m_pendingSeek->targetUs; } }
                    Logger::info(LogCategory::Vod,
                        "DEMUX_PENDING_OBSERVED sid=%llu pendingSeq=%llu pendingTarget=%lld transitionActive=%d paused=%d executing=%d ioPhase=%d",
                        (unsigned long long)sid, (unsigned long long)ps, (long long)pt,
                        (int)m_seekTransitionActive.load(), (int)isPaused, (int)hasExecuting,
                        (int)(m_ioInterruptContext ? m_ioInterruptContext->phase.load() : IOPhase::Idle));
                }
            } else { diagPendObsCount = 0; }
        }

        // ── Stall watchdog ──
        {
            bool hasPending = false;
            { std::lock_guard<std::mutex> lk(m_seekMutex); hasPending = m_pendingSeek.has_value(); }
            if (hasPending && !m_paused.load(std::memory_order_acquire)) {
                if (diagPendingSinceUs == 0)
                    diagPendingSinceUs = diagSteadyNowUs();
                int64_t stalledMs = (diagSteadyNowUs() - diagPendingSinceUs) / 1000;
                if (stalledMs > 500 && diagStallDumpCount < 2) {
                    diagStallDumpCount++;
                    uint64_t ps = 0; int64_t pt = 0;
                    { std::lock_guard<std::mutex> lk(m_seekMutex);
                        if (m_pendingSeek) { ps = m_pendingSeek->requestSequence; pt = m_pendingSeek->targetUs; } }
                    IOPhase ioPh = m_ioInterruptContext ? m_ioInterruptContext->phase.load(std::memory_order_acquire) : IOPhase::Idle;
                    Logger::warn(LogCategory::Vod,
                        "SEEK_STALL_DUMP sid=%llu pendingSeq=%llu pendingTarget=%lld stalledMs=%lld transitionActive=%d ioPhase=%d demuxPhase=%d vPktBytes=%d aPktBytes=%d",
                        (unsigned long long)sid, (unsigned long long)ps, (long long)pt, (long long)stalledMs,
                        (int)m_seekTransitionActive.load(), (int)ioPh, (int)m_diagDemuxPhase.load(),
                        m_videoTrackBuffer.getByteSize(), m_audioTrackBuffer.getByteSize());
                }
            } else {
                diagPendingSinceUs = 0; diagStallDumpCount = 0;
            }
        }

        // ── Seek check ──
        m_diagDemuxPhase.store(DemuxDiagPhase::CheckingSeek, std::memory_order_relaxed);
        DemuxSeekOutcome seekOutcome;
        if (task->callbacks.processPendingSeek) {
            seekOutcome = task->callbacks.processPendingSeek(sid, fmtCtx);
        }
        if (seekOutcome.aborted) break;

        // ── Pause ──
        if (m_paused.load(std::memory_order_acquire)) {
            m_diagDemuxPhase.store(DemuxDiagPhase::Paused, std::memory_order_relaxed);
            sleepForMs(10); continue;
        }

        // ── M2: BufferController diagnostic (~1 Hz, before backpressure) ──
        {
            int64_t nowUs = diagSteadyNowUs();
            if (nowUs - diagLastBufferCtlUs >= 5'000'000) {
                diagLastBufferCtlUs = nowUs;
                const auto audioStats = m_audioTrackBuffer.statistics();
                const auto videoStats = m_videoTrackBuffer.statistics();
                const int curAudioIdx = m_activeAudioStreamIndex.load(std::memory_order_acquire);
                const auto diag = BufferController::analyze(
                    audioStats, videoStats,
                    curAudioIdx >= 0, videoIdx >= 0,
                    kBufferLimits);
                Logger::info(LogCategory::Vod,
                    "BUFFER_CTL_SNAPSHOT sid=%llu gen=%llu audioBytes=%d audioPkts=%d audioPeak=%llu audioFill=%d videoBytes=%d videoPkts=%d videoPeak=%llu videoFill=%d flags=%u",
                    (unsigned long long)sid, (unsigned long long)m_seekGeneration.load(std::memory_order_acquire),
                    audioStats.currentBytes, audioStats.packetCount, (unsigned long long)audioStats.peakBytes, diag.audioFillPermille,
                    videoStats.currentBytes, videoStats.packetCount, (unsigned long long)videoStats.peakBytes, diag.videoFillPermille,
                    diag.flags);
                if (diag.flags != diagLastBufferFlags) {
                    diagLastBufferFlags = diag.flags;
                    Logger::info(LogCategory::Vod,
                        "BUFFER_CTL_STATE_CHANGED sid=%llu gen=%llu flags=%u audioFill=%d videoFill=%d",
                        (unsigned long long)sid, (unsigned long long)m_seekGeneration.load(std::memory_order_acquire),
                        diag.flags, diag.audioFillPermille, diag.videoFillPermille);
                }
            }
        }

        // ── Backpressure ──
        const int curAudioIdx = m_activeAudioStreamIndex.load(std::memory_order_acquire);
        {
            uint64_t curGen = m_seekGeneration.load(std::memory_order_acquire);
            if (curGen != diagStallGen) { diagStallGen = curGen; diagStallWindowEndUs = diagSteadyNowUs() + 2'000'000; diagVideoBpStalls = 0; diagAudioBpStalls = 0; }
            bool inRecovery = (diagStallWindowEndUs > 0) && (diagSteadyNowUs() < diagStallWindowEndUs) && !seekTransitionActive();
            if (videoIdx >= 0 && m_videoTrackBuffer.getByteSize() >= kVideoPacketLimitBytes) {
                m_diagDemuxPhase.store(DemuxDiagPhase::WaitVideoCapacity, std::memory_order_relaxed);
                auto t0 = std::chrono::steady_clock::now();
                auto wr = m_videoTrackBuffer.waitUntilBelow(kVideoPacketLimitBytes);
                auto t1 = std::chrono::steady_clock::now();
                int64_t elapsed = diagDurationMs(t0, t1);
                int64_t vwUs = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
                dmxProfile.videoWaitCalls++;
                dmxProfile.videoWaitTotalUs += vwUs;
                if (vwUs > dmxProfile.videoWaitMaxUs) dmxProfile.videoWaitMaxUs = vwUs;
                if (elapsed > 0) dmxProfile.videoBlocked++;
                if (elapsed > 50 && inRecovery && diagVideoBpStalls++ < 3) Logger::warn(LogCategory::Vod,
                    "QUEUE_STALL queue=videoPacket op=waitUntilBelow dur=%lld gen=%llu", (long long)elapsed, (unsigned long long)curGen);
                if (wr == QueueWaitResult::Aborted) break;
                if (wr == QueueWaitResult::SeekRequested) {
                    Logger::info(LogCategory::Vod, "QUEUE_WAIT_EXIT queue=videoPacket reason=seek\n");
                    continue;
                }
            }
            // ── P0-1B-1B-3: AudioTrackBuffer pressure detection ──
            if (curAudioIdx >= 0) {
                const auto pSnap = audioPrerollSnapshot();
                if (pSnap.enforcementEnabled &&
                    pSnap.state == AudioPrerollState::WindowFull &&
                    pSnap.sid == sid) {
                    const uint64_t currentBytes = static_cast<uint64_t>(m_audioTrackBuffer.getByteSize());
                    const uint64_t packetBytes = packet->size > 0 ? static_cast<uint64_t>(packet->size) : 0ULL;
                    const uint64_t limitBytes = static_cast<uint64_t>(kAudioPacketLimitBytes);
                    // Test override for pressure threshold
                    static int64_t testPressureBytes = []() -> int64_t {
                        const char* v = std::getenv("PLAYER_TEST_AUDIO_TRACK_PRESSURE_BYTES");
                        return v ? std::atoll(v) : 0;
                    }();
                    const uint64_t pressureBytes = (testPressureBytes > 0)
                        ? static_cast<uint64_t>(testPressureBytes)
                        : limitBytes * 900ULL / 1000ULL;
                    if (currentBytes >= pressureBytes ||
                        packetBytes >= pressureBytes - currentBytes) {
                        Logger::warn(LogCategory::Vod,
                            "AUDIO_PREROLL_TRACK_PRESSURE sid=%llu gen=%llu seq=%llu "
                            "currentBytes=%llu packetBytes=%llu pressureBytes=%llu limitBytes=%llu",
                            (unsigned long long)pSnap.sid, (unsigned long long)pSnap.gen,
                            (unsigned long long)pSnap.seq,
                            (unsigned long long)currentBytes, (unsigned long long)packetBytes,
                            (unsigned long long)pressureBytes, (unsigned long long)limitBytes);
                        tryBypassAvPreroll(pSnap.sid, pSnap.gen, pSnap.seq, "audio_track_pressure");
                    }
                }
            }

            if (curAudioIdx >= 0 && m_audioTrackBuffer.getByteSize() >= kAudioPacketLimitBytes) {
                m_diagDemuxPhase.store(DemuxDiagPhase::WaitAudioCapacity, std::memory_order_relaxed);
                auto t0 = std::chrono::steady_clock::now();
                auto wr = m_audioTrackBuffer.waitUntilBelow(kAudioPacketLimitBytes);
                auto t1 = std::chrono::steady_clock::now();
                int64_t elapsed = diagDurationMs(t0, t1);
                int64_t awUs = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
                dmxProfile.audioWaitCalls++;
                dmxProfile.audioWaitTotalUs += awUs;
                if (awUs > dmxProfile.audioWaitMaxUs) dmxProfile.audioWaitMaxUs = awUs;
                if (elapsed > 0) dmxProfile.audioBlocked++;
                if (elapsed > 50 && inRecovery && diagAudioBpStalls++ < 3) Logger::warn(LogCategory::Vod,
                    "QUEUE_STALL queue=audioPacket op=waitUntilBelow dur=%lld gen=%llu", (long long)elapsed, (unsigned long long)curGen);
                if (wr == QueueWaitResult::Aborted) break;
                if (wr == QueueWaitResult::SeekRequested) {
                    Logger::info(LogCategory::Vod, "QUEUE_WAIT_EXIT queue=audioPacket reason=seek\n");
                    continue;
                }
            }
        }
        if (task->abortRequested.load(std::memory_order_acquire)) break;

        if (m_ioInterruptContext) m_ioInterruptContext->phase.store(IOPhase::ReadFrame, std::memory_order_release);
        m_diagDemuxPhase.store(DemuxDiagPhase::ReadFrame, std::memory_order_relaxed);
        // Before-read diag if pending exists
        { bool hasPend = false; { std::lock_guard<std::mutex> lk(m_seekMutex); hasPend = m_pendingSeek.has_value(); }
          if (hasPend) Logger::info(LogCategory::Vod, "DEMUX_BEFORE_READ sid=%llu hasPending=1\n", (unsigned long long)sid); }
        auto tBeforeRead = std::chrono::steady_clock::now();
        int ret = av_read_frame(fmtCtx, packet);
        auto tAfterRead = std::chrono::steady_clock::now();
        int64_t readUs = std::chrono::duration_cast<std::chrono::microseconds>(tAfterRead - tBeforeRead).count();
        auto readElapsed = diagDurationMs(tBeforeRead, tAfterRead);
        dmxProfile.readCalls++;
        dmxProfile.readTotalUs += readUs;
        if (readUs > dmxProfile.readMaxUs) dmxProfile.readMaxUs = readUs;
        { bool hasPend = false; { std::lock_guard<std::mutex> lk(m_seekMutex); hasPend = m_pendingSeek.has_value(); }
          if (hasPend || readElapsed > 500)
            Logger::info(LogCategory::Vod, "DEMUX_AFTER_READ sid=%llu ret=%d elapsed=%lld hasPending=%d\n",
                (unsigned long long)sid, ret, (long long)readElapsed, (int)hasPend); }
        if (m_ioInterruptContext) m_ioInterruptContext->phase.store(IOPhase::Idle, std::memory_order_release);

        if (ret < 0) {
            if (ret == AVERROR_EXIT) { dmxProfile.readInterrupted++;
                if (task->abortRequested.load(std::memory_order_acquire)) break;
                if (m_ioInterruptContext && m_ioInterruptContext->seekInterruptRequested.exchange(false, std::memory_order_acq_rel)) {
                    Logger::info(LogCategory::Vod, "SEEK_WAKE_CONSUME sid=%llu\n", (unsigned long long)sid);
                    av_packet_unref(packet);
                    continue;
                }
                Logger::warn(LogCategory::Vod, "DEMUX_AVERROR_EXIT_UNKNOWN sid=%llu\n", (unsigned long long)sid);
                av_packet_unref(packet); sleepForMs(50); continue;
            }
            if (ret == AVERROR_EOF) {
                dmxProfile.readEof++;
                // ── P0-1B-1B-3: EOF bypass for audio preroll ──
                if (!eofSent) {
                    const auto eofSnap = audioPrerollSnapshot();
                    if (eofSnap.enforcementEnabled &&
                        eofSnap.state == AudioPrerollState::WindowFull &&
                        eofSnap.sid == sid) {
                        tryBypassAvPreroll(eofSnap.sid, eofSnap.gen, eofSnap.seq, "end_of_stream");
                    }
                }
                if (!eofSent) {
                    eofSent = true;
                    m_videoTrackBuffer.push(PacketItem::makeFlushMarker());
                    m_audioTrackBuffer.push(PacketItem::makeFlushMarker());
                    m_videoTrackBuffer.signalEndOfStream();
                    m_audioTrackBuffer.signalEndOfStream();
                }
                // EOF wait: poll for Seek or Stop, no repeated av_read_frame
                {
                    bool resumeReading = false;
                    while (!task->abortRequested.load(std::memory_order_acquire)
                           && isSessionActive(task->sessionId)) {
                        DemuxSeekOutcome outcome;
                        if (task->callbacks.processPendingSeek)
                            outcome = task->callbacks.processPendingSeek(sid, fmtCtx);
                        if (outcome.aborted) break;
                        if (outcome.handled && outcome.succeeded) {
                            eofSent = false; resumeReading = true; break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                    if (!resumeReading) break;
                }
                continue;
            }
            if (task->abortRequested.load(std::memory_order_acquire)) break;
            if (ret == AVERROR(EAGAIN)) { dmxProfile.readEagain++; sleepForMs(5); continue; }

            dmxProfile.readErrors++;
            auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if (consecutiveReadErrors == 0) firstErrorUs = nowUs;
            consecutiveReadErrors++;
            if (consecutiveReadErrors <= 3 || nowUs - lastErrorLogUs > 1'000'000) {
                char err[256]; av_strerror(ret, err, sizeof(err));
                lastErrorLogUs = nowUs;
                Logger::warn(LogCategory::Vod, "DEMUX_READ_ERROR ret=%d error=%s consecutive=%d\n", ret, err, consecutiveReadErrors);
            }
            if (consecutiveReadErrors > 100 || (firstErrorUs > 0 && nowUs - firstErrorUs > 10'000'000)) {
                Logger::error(LogCategory::Vod, "DEMUX_FATAL consecutive=%d\n", consecutiveReadErrors);
                break;
            }
            sleepForMs(50);
            continue;
        }

        consecutiveReadErrors = 0; firstErrorUs = 0;
        dmxProfile.readPackets++;

        const SeekGeneration packetGen = m_seekGeneration.load(std::memory_order_acquire);
        if (packet->stream_index == videoIdx) {
            m_diagDemuxPhase.store(DemuxDiagPhase::PushVideoPacket, std::memory_order_relaxed);
            auto vpT0 = std::chrono::steady_clock::now();
            AVPacket* clone = av_packet_clone(packet);
            if (clone) {
                if (m_diagTokenValid.load(std::memory_order_acquire) && packetGen == m_diagSeekToken.generation) {
                    static uint64_t diagLastVidGen = 0;
                    if (packetGen != diagLastVidGen) { diagLastVidGen = packetGen;
                        auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                        Logger::info(LogCategory::Video,
                            "SEEK_VIDEO_FIRST_PACKET sid=%llu gen=%llu pts=%lld deltaMs=%lld",
                            (unsigned long long)sid, (unsigned long long)packetGen,
                            (long long)(packet->pts != AV_NOPTS_VALUE ? packet->pts : -1),
                            (long long)((nowUs - m_diagSeekToken.t0Us) / 1000));
                    }
                }
                m_videoTrackBuffer.push(PacketItem::makeData(sid, packetGen, clone));
                int64_t vpUs = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - vpT0).count();
                dmxProfile.videoPush++;
                dmxProfile.videoPushTotalUs += vpUs;
            }
        } else if (packet->stream_index == curAudioIdx) {
            m_diagDemuxPhase.store(DemuxDiagPhase::PushAudioPacket, std::memory_order_relaxed);
            auto apT0 = std::chrono::steady_clock::now();
            AVPacket* clone = av_packet_clone(packet);
            if (clone) {
                if (m_diagTokenValid.load(std::memory_order_acquire) && packetGen == m_diagSeekToken.generation) {
                    static uint64_t diagLastAudGen = 0;
                    if (packetGen != diagLastAudGen) { diagLastAudGen = packetGen;
                        auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                        Logger::info(LogCategory::Audio,
                            "SEEK_AUDIO_FIRST_PACKET sid=%llu gen=%llu pts=%lld deltaMs=%lld",
                            (unsigned long long)sid, (unsigned long long)packetGen,
                            (long long)(packet->pts != AV_NOPTS_VALUE ? packet->pts : -1),
                            (long long)((nowUs - m_diagSeekToken.t0Us) / 1000));
                    }
                }
                m_audioTrackBuffer.push(PacketItem::makeData(sid, packetGen, clone));
                int64_t apUs = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - apT0).count();
                dmxProfile.audioPush++;
                dmxProfile.audioPushTotalUs += apUs;
            }
        }
        av_packet_unref(packet);

        // ── Demux profile dump (~2s interval) ──
        {
            int64_t nowUs = diagSteadyNowUs();
            if (nowUs - dmxProfile.lastDumpUs >= kDemuxProfileDumpIntervalUs) {
                const auto aStats = m_audioTrackBuffer.statistics();
                const auto vStats = m_videoTrackBuffer.statistics();
                dmxProfileEmit(nowUs, aStats.currentBytes, aStats.packetCount,
                               vStats.currentBytes, vStats.packetCount);
            }
        }
    }
    av_packet_free(&packet);
    Logger::info(LogCategory::Vod, "DEMUX_THREAD_EXIT sid=%llu\n", (unsigned long long)task->sessionId);
}

// ── Queries ──
PlayerState PlayerCore::state() const { std::lock_guard<std::mutex> lock(m_lifecycleMutex); return m_state; }
bool PlayerCore::isOpening() const { std::lock_guard<std::mutex> lock(m_lifecycleMutex); return m_state == PlayerState::Opening; }
bool PlayerCore::isStopping() const { std::lock_guard<std::mutex> lock(m_lifecycleMutex); return m_state == PlayerState::Stopping; }
bool PlayerCore::isActive() const { std::lock_guard<std::mutex> lock(m_lifecycleMutex); return m_state == PlayerState::Active; }
bool PlayerCore::isSessionActive() const { std::lock_guard<std::mutex> lock(m_lifecycleMutex); return m_state == PlayerState::Active; }
bool PlayerCore::isSessionActive(uint64_t sid) const { std::lock_guard<std::mutex> lock(m_lifecycleMutex); return m_state == PlayerState::Active && m_sessionId == sid; }
bool PlayerCore::isSessionValid(uint64_t sid) const { std::lock_guard<std::mutex> lock(m_lifecycleMutex); return sid != 0 && sid == m_sessionId && m_state == PlayerState::Opening; }
SessionId PlayerCore::currentSession() const { std::lock_guard<std::mutex> lock(m_lifecycleMutex); return m_sessionId; }
