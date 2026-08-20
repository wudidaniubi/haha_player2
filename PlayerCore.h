#pragma once

// Phase 17A-2: lifecycle + session + pause + ended + open ownership.
// PlayerCore is pure C++ — no Qt headers, no QObject inheritance.
// Step 3.1: AVFormatContext + Open thread + interrupt context ownership.

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include <chrono>
#include "PlayerOpenTypes.h"
#include "TrackBuffer.h"
#include "AVFrameQueue.h"
#include "AudioFrameQueue.h"
#include "DemuxTypes.h"

// Diagnostic timing helpers (used by thread functions)
inline int64_t diagSteadyNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
template<typename T>
inline int64_t diagDurationMs(T start, T end) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
}

struct AVFormatContext;
struct AVFormatContextDeleter {
    void operator()(AVFormatContext* ctx) const noexcept;
};
using FormatContextPtr = std::unique_ptr<AVFormatContext, AVFormatContextDeleter>;

enum class PlayerState { Idle, Opening, Active, Stopping, Error };

struct StopResult {
    bool accepted{false};
    PlayerState previousState{PlayerState::Idle};
    uint64_t stoppedSessionId{0};
};

enum class IOPhase : uint8_t { Open, Idle, ReadFrame, Seek };
enum class PrerollGateState : uint8_t { Inactive, Waiting, Opened, Submitting, Committed, Cancelled, Bypassed };
enum class AudioPrerollState : uint8_t { Inactive, Holding, WindowFull, Releasing, Released, Cancelled, Failed };
enum class AudioPrerollTerminalReason : uint8_t { None, Stop, SessionChanged, Superseded, Overflow, IdentityMismatch, InternalError };

struct IOInterruptContext {
    std::atomic<bool> abortRequested{false};
    std::atomic<bool> timeoutReached{false};
    std::atomic<bool> seekInterruptRequested{false};
    std::atomic<IOPhase> phase{IOPhase::Open};
    int64_t openStartUs{0};
    int64_t openTimeoutUs{0};
};

struct OpenTask {
    uint64_t sessionId{0};
    std::thread thread;
    std::shared_ptr<IOInterruptContext> interrupt;
    std::atomic<bool> resultProduced{false};
};

struct PlayerCallbacks {
    std::function<void(PlayerState)> onStateChanged;
    std::function<void(bool)>        onPausedChanged;
    std::function<void(bool)>        onEndedChanged;
    std::function<void(OpenResult)>  onOpenResult;
};

class PlayerCore {
public:
    PlayerCore();
    ~PlayerCore();

    PlayerCore(const PlayerCore&) = delete;
    PlayerCore& operator=(const PlayerCore&) = delete;

    // ── Lifecycle ──
    SessionId   beginOpen();
    bool        completeOpen(SessionId sid);
    bool        failOpen(SessionId sid);
    StopResult requestStop();
    bool       markStopped();
    bool       completeStoppedOpen(uint64_t stoppedSid);
    bool       finishStoppedOpen(uint64_t stoppedSid);
    bool       finishActiveStop(uint64_t stoppedSid);

    // ── Open ──
    bool startOpen(uint64_t sid, const OpenRequest& request);
    bool joinOpenTask(uint64_t sid);

    // ── FormatContext borrowing (Controller transitions only) ──
    AVFormatContext* borrowPreparedFormatContext(uint64_t sid);
    bool releasePreparedInput(uint64_t sid);

    // ── Pause / Resume ──
    bool requestPause();
    bool requestResume();
    bool isPaused() const;

    // ── Playback Ended ──
    bool markPlaybackEnded(uint64_t sid);
    bool clearPlaybackEnded(uint64_t sid);
    bool isPlaybackEnded() const;

    // ── Queue borrowing refs (data path — Controller uses for produce/consume) ──
    AudioTrackBuffer& audioTrackBuffer();
    VideoTrackBuffer& videoTrackBuffer();

    // Transitional compatibility (migrate callers to audioTrackBuffer/videoTrackBuffer)
    AudioTrackBuffer& audioPacketQueue();
    VideoTrackBuffer& videoPacketQueue();
    AVFrameQueue&  videoFrameQueue();
    AudioFrameQueue& audioPcmQueue();

    // ── Unified Queue lifecycle (session-gated — Core controls, Controller triggers) ──
    void preparePlaybackQueues(uint64_t sid);
    bool clearPlaybackQueuesForSuccessfulSeek(uint64_t sid, uint64_t generation);
    void abortPlaybackQueues(uint64_t stoppedSid);
    void clearStoppedPlaybackQueues(uint64_t stoppedSid);

    // ── Audio track switch (lifecycle-gated) ──
    bool beginAudioTrackSwitch(uint64_t sid);
    bool completeAudioTrackSwitch(uint64_t sid);
    bool updateActiveAudioStream(uint64_t sid, int streamIndex);

    // ── Seek target history (session-aware) ──
    void publishSeekTarget(SessionId sid, SeekGeneration generation, int64_t targetUs);
    bool seekTargetFor(SessionId sid, SeekGeneration generation, int64_t& targetUs) const;

    // ── Seek ──
    SeekSubmitResult submitSeek(uint64_t sid, int64_t targetUs);
    bool takePendingSeekForExecution(uint64_t sid, SeekRequest& out);
    bool completeSeekExecution(uint64_t sid, uint64_t seq, bool succeeded, bool aborted);
    SeekExecutionResult executeSeekTransaction(const SeekRequest& request, ISeekExecutionHooks* hooks);
    uint64_t currentSeekGeneration() const;
    bool seekTransitionActive() const;

    // ── Demux Thread ──
    bool startDemux(uint64_t sid, const DemuxSessionConfig& config, DemuxCallbacks callbacks);
    bool requestDemuxStop(uint64_t stoppedSid);
    bool joinDemux(uint64_t stoppedSid);
    bool hasJoinableDemuxThread() const;

private:
    void demuxThreadMain(DemuxTask* task);

public:
    // ── Queries ──
    PlayerState state() const;
    bool isOpening() const;
    bool isStopping() const;
    bool isActive() const;
    bool isSessionActive() const;
    bool isSessionActive(uint64_t sid) const;  // session-gated variant
    bool isSessionValid(uint64_t sid) const;
    SessionId currentSession() const;

    // ── Callbacks ──
    void setCallbacks(PlayerCallbacks cbs);
    void clearCallbacks();

    // ── Preroll gate reports (called by decoder threads) ──
    void reportAudioPrerollReady(SessionId sid, SeekGeneration gen, int64_t ptsUs);
    void reportVideoPrerollReady(SessionId sid, SeekGeneration gen, int64_t ptsUs);

    // ── Unified audio PCM submission (single entry for direct + SoundTouch paths) ──
    void submitDecodedAudio(AudioPcmItem&& item);

    // ── Preroll gate query (called by Render thread) ────────────
    bool isPrerollGateCancelledFor(SessionId sid, SeekGeneration gen) const;

    // ── P1: Atomic early-drop evaluation (TOCTOU-safe, single-lock snapshot) ──
    enum class PrerollEarlyDropDecision : uint8_t {
        Drop,      // framePtsUs < targetUs under lock — safe to drop before HW transfer
        Keep,      // keep the frame (PTS >= target or PTS invalid)
        Inactive   // preroll not active for this sid/gen — skip early check entirely
    };
    PrerollEarlyDropDecision evaluatePrerollEarlyDrop(SessionId sid, SeekGeneration gen, int64_t framePtsUs) const;
    bool isPrerollGateSubmittingFor(SessionId sid, SeekGeneration gen) const;
    bool cancelPrerollGateForSubmitFailure(SessionId sid, SeekGeneration gen, const char* reason);

    // ── AV Preroll configuration ────────────────────────────────
    bool avPrerollEnabled() const;
    bool isAvPrerollActiveFor(SessionId sid, SeekGeneration gen) const;

    // ── P0-1B-R0 diagnostic snapshot ────────────────────────────
    void diagSetVirtualWindowSnapshot(std::uint64_t pushBytes, int currentBytes);

    // ── Audio Preroll state machine ────────────────────────────
    struct AudioPrerollSnapshot {
        AudioPrerollState state{AudioPrerollState::Inactive};
        SessionId sid{0}; SeekGeneration gen{0}; uint64_t seq{0};
        int64_t targetUs{0}; int64_t commonStartUs{AV_NOPTS_VALUE};
        bool enforcementEnabled{false};
        bool releaseRequested{false};
        AudioPrerollTerminalReason terminalReason{AudioPrerollTerminalReason::None};
    };
    void initAudioPreroll(SessionId sid, SeekGeneration gen, uint64_t seq, int64_t targetUs, bool enforcementEnabled);
    AudioPrerollSnapshot audioPrerollSnapshot() const;
    bool markAudioPrerollWindowFull(SessionId sid, SeekGeneration gen, uint64_t seq);
    bool markAudioPrerollReleased(SessionId sid, SeekGeneration gen, uint64_t seq);

    // ── Preroll first-video reservation (2D: atomic cross-state-machine) ──
    enum class PrerollVideoReserveResult : uint8_t {
        Reserved,              // Gate Opened → Submitting, Audio WindowFull → Releasing
        Waiting,               // Gate not yet Opened
        TooEarly,              // videoPtsUs < commonStartUs
        CancelledOrStale,      // Gate Cancelled/Inactive or identity mismatch
        Bypassed,              // Gate Bypassed — keep frame, go normal audio master
        AlreadySubmitting,     // Another frame already holds the reservation
        AlreadyCommitted,      // First video already committed
        AudioUnavailable       // requireAudio=true but AudioPreroll not WindowFull
    };

    struct PrerollVideoReserveDecision {
        PrerollVideoReserveResult result{PrerollVideoReserveResult::CancelledOrStale};
        int64_t commonStartUs{AV_NOPTS_VALUE};
    };

    PrerollVideoReserveDecision tryReservePrerollFirstVideo(SessionId sid, SeekGeneration gen, int64_t videoPtsUs);
    bool confirmPrerollFirstVideoSubmitted(SessionId sid, SeekGeneration gen);
    bool cancelAudioPreroll(SessionId sid, SeekGeneration gen, AudioPrerollTerminalReason reason);
    bool failAudioPreroll(SessionId sid, SeekGeneration gen, AudioPrerollTerminalReason reason);
    bool cancelActiveAudioPreroll(AudioPrerollTerminalReason reason);

private:
    mutable std::mutex m_lifecycleMutex;
    PlayerState  m_state{PlayerState::Idle};
    uint64_t     m_sessionId{0};
    uint64_t     m_stoppingSessionId{0};

    std::atomic<bool> m_paused{false};
    std::atomic<bool> m_ended{false};

    // Open ownership
    std::unique_ptr<OpenTask> m_openTask;
    bool m_openPrepared{false};
    FormatContextPtr m_formatCtx;
    std::shared_ptr<IOInterruptContext> m_ioInterruptContext;

    // Playback queues — all four owned by Core
    AudioTrackBuffer m_audioTrackBuffer;
    VideoTrackBuffer m_videoTrackBuffer;
    AVFrameQueue    m_videoFrameQueue;
    AudioFrameQueue m_audioPcmQueue;
    std::mutex      m_queueLifecycleMutex;

    // Dynamic audio stream selection for Demux (supports track switch)
    std::atomic<int> m_activeAudioStreamIndex{-1};

    void resetSeekStateForNewSession(SessionId sid);

    // Thread phase diagnostics (atomic, for stall detection)
    enum class DemuxDiagPhase : uint8_t { Idle, LoopTop, CheckingSeek, WaitVideoCapacity, WaitAudioCapacity,
        PushVideoPacket, PushAudioPacket, ReadFrame, ExecutingSeek, Paused, Exiting };
    enum class DecodeDiagPhase : uint8_t { Idle, WaitPacket, Decoding, WaitFrameCapacity, Preroll, Stopping };
    enum class RenderDiagPhase : uint8_t { Idle, WaitFrame, WaitClock, SyncWait, Submit, Stopping };
    std::atomic<DemuxDiagPhase> m_diagDemuxPhase{DemuxDiagPhase::Idle};
    std::atomic<DecodeDiagPhase> m_diagVideoDecPhase{DecodeDiagPhase::Idle};
    std::atomic<DecodeDiagPhase> m_diagAudioDecPhase{DecodeDiagPhase::Idle};
    std::atomic<RenderDiagPhase> m_diagRenderPhase{RenderDiagPhase::Idle};

    // ── Seek Preroll Gate ──────────────────────────────────────
    struct SeekPrerollSnapshot {
        uint64_t sid{0}; uint64_t gen{0}; uint64_t seq{0}; int64_t targetUs{0};
        PrerollGateState state{PrerollGateState::Inactive};
        bool requireAudio{false}; bool requireVideo{false};
        bool audioReady{false}; int64_t audioReadyPtsUs{0}; int64_t audioReadyEventUs{0};
        bool videoReady{false}; int64_t videoReadyPtsUs{0}; int64_t videoReadyEventUs{0};
        int64_t commonStartUs{0}; int64_t beginEventUs{0};
    };

    void initPrerollGate(SessionId sid, SeekGeneration gen, uint64_t seq, int64_t targetUs,
                         bool requireAudio, bool requireVideo);
    void cancelPrerollGate(const char* reason);
    bool tryBypassAvPreroll(SessionId sid, SeekGeneration gen, uint64_t seq, const char* reason);

    mutable std::mutex m_prerollMutex;
    struct PrerollGate {
        PrerollGateState state{PrerollGateState::Inactive};
        SessionId sid{0}; SeekGeneration gen{0}; uint64_t seq{0}; int64_t targetUs{0};
        bool requireAudio{false}; bool requireVideo{false};
        bool audioReady{false}; int64_t audioReadyPtsUs{0}; int64_t audioReadyEventUs{0};
        bool videoReady{false}; int64_t videoReadyPtsUs{0}; int64_t videoReadyEventUs{0};
        int64_t commonStartUs{0}; int64_t beginEventUs{0};
    } m_prerollGate;

    // ── P0-1B-R0: Virtual window snapshot (diagnostic only, relaxed atomic) ──
    std::atomic<std::uint64_t> m_diagWindowPushBytes{0};
    std::atomic<int> m_diagWindowCurrentBytes{0};

    // ── Audio Preroll State Machine ────────────────────────────
    bool m_avPrerollConfiguredEnabled{false};
    mutable std::mutex m_audioPrerollMutex;
    struct AudioPrerollContext {
        AudioPrerollState state{AudioPrerollState::Inactive};
        SessionId sid{0}; SeekGeneration gen{0}; uint64_t seq{0};
        int64_t targetUs{0}; int64_t commonStartUs{AV_NOPTS_VALUE};
        bool enforcementEnabled{false};
        bool releaseRequested{false};
        AudioPrerollTerminalReason terminalReason{AudioPrerollTerminalReason::None};
    } m_audioPreroll;

    // Seek timeline diagnostics
    struct SeekDiagToken { uint64_t sessionId{0}; uint64_t generation{0}; uint64_t seekSeq{0}; int64_t targetUs{0}; int64_t t0Us{0}; };
    SeekDiagToken m_diagSeekToken;
    std::atomic<bool> m_diagTokenValid{false};

    // Seek target history: ring buffer of (sessionId, generation, targetUs)
    static constexpr size_t kSeekTargetHistorySize = 16;
    struct SeekTargetRecord { SessionId sessionId{}; SeekGeneration generation{}; int64_t targetUs{0}; };
    std::array<SeekTargetRecord, kSeekTargetHistorySize> m_seekTargetHistory{};

    // Seek state
    mutable std::mutex m_seekMutex;
    std::optional<SeekRequest> m_pendingSeek;
    std::optional<SeekRequest> m_executingSeek;
    std::optional<SeekRequest> m_deferredSeek;
    uint64_t m_nextSeekSeq{1};
    std::atomic<uint64_t> m_seekGeneration{0};
    std::atomic<bool> m_seekTransitionActive{false};

    std::unique_ptr<DemuxTask> m_demuxTask;

    PlayerCallbacks m_callbacks;
    std::mutex      m_cbMutex;

    void openThreadFunc(uint64_t sid, const OpenRequest& request, std::shared_ptr<IOInterruptContext> interrupt);

    void emitState(PlayerState s);
    void emitPausedChanged(bool paused);
    void emitEndedChanged(bool ended);
    void emitOpenResult(OpenResult r);
};
