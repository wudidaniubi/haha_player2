#include "VodController.h"
#include "QtAudioOutput.h"
#include "PlayerCore.h"
#include "Logger.h"
#include <QDebug>
#include <algorithm>

Q_LOGGING_CATEGORY(lcVRen, "media.vren")
#define lcVod lcVRen

void VodController::runVideoRender(uint64_t threadSid)
{
    qCDebug(lcVod) << "▶️ [V-Render线程] 已启动";
    AVFormatContext* mySessionAnchor = m_borrowedFormatCtx;
    const double diagVideoTimeBase = m_videoTimeBase;

    // ── Integer PTS conversion (snapshot timebase once at thread start) ──
    const AVRational videoStreamTimeBase =
        (m_borrowedFormatCtx && m_videoStreamIdx >= 0)
            ? m_borrowedFormatCtx->streams[m_videoStreamIdx]->time_base
            : AVRational{1, 90000};
    auto framePtsToUs = [videoStreamTimeBase](int64_t ts) -> int64_t {
        if (ts == AV_NOPTS_VALUE) return AV_NOPTS_VALUE;
        return av_rescale_q(ts, videoStreamTimeBase, AV_TIME_BASE_Q);
    };

    // ── 2D-2B: Preroll first-video path (per-transaction, checked via isAvPrerollActiveFor) ──
    Logger::info(LogCategory::Video, "VIDEO_PREROLL_CONFIG enabled=%d\n", (int)m_core->avPrerollEnabled());
    using ReserveResult = PlayerCore::PrerollVideoReserveResult;
    bool prerollReservedFrame = false;
    SessionId diagSubmitSid = 0;
    SeekGeneration diagSubmitGen = 0;
    int64_t diagPrerollWaitingHeld = 0;
    int64_t diagPrerollAlignmentDropped = 0;
    int64_t diagPrerollReserved = 0;
    int64_t diagPrerollConfirmed = 0;
    int64_t diagPrerollConfirmFailed = 0;
    int64_t diagRendererNotReadyRetries = 0;
    int64_t diagRendererNotReadyDroppedFrames = 0;
    int64_t diagRendererRejectedFrames = 0;
    int64_t diagRendererFailedFrames = 0;

    // ── A/V Sync recovery window statistics ──
    uint64_t diagRenderGen = 0;
    int64_t  diagRenderTargetUs = 0;
    int64_t  diagFirstRenderPtsUs = 0;
    int64_t  diagFirstAudioClockUs = 0;
    bool     diagFirstRenderForGen = false;
    int      diagBeforeTargetRendered = 0;
    int      diagWaitedFrames = 0, diagWaitedTotalMs = 0;
    int      diagDroppedLateFrames = 0;
    int      diagRenderedNoWaitFrames = 0;
    int      diagRenderedFrames = 0;
    int64_t  diagMaxBehindUs = 0;
    int      diagRecoveryFrames = 0;
    // Recovery window control
    bool     recoveryEligible{false};   // gen>0 && target found
    bool     recoveryStarted{false};
    bool     recoveryCompleted{false};
    int64_t  recoveryStartSteadyUs{0};
    int64_t  frozenRecoveryMs{0};

    // QUEUE_STALL
    uint64_t diagStallGen = 0;
    int64_t  diagStallWindowEndUs = 0;
    int      diagFramePopStalls = 0;

    // ── Throughput diagnostics (zero behavior change) ──
    SessionId      diagTputSid{0};
    SeekGeneration diagTputGen{0};
    bool           diagTputHasData{false};
    int64_t        diagTputStartWallUs{0};
    int64_t        diagTputPoppedFrames{0};
    int64_t        diagTputSubmittedFrames{0};
    int64_t        diagTputSyncDroppedFrames{0};
    int64_t        diagTputStaleDiscardedFrames{0};
    int64_t        diagTputCancelledFrames{0};
    int64_t        diagTputHeldEntered{0};    // intermediate, not a final state
    int64_t        diagTputFirstSubmittedPtsUs{AV_NOPTS_VALUE};
    int64_t        diagTputLastSubmittedPtsUs{AV_NOPTS_VALUE};
    int64_t        diagTputQueueSizeSum{0};
    int64_t        diagTputQueueSizeSamples{0};
    int64_t        diagTputQueueSizeMax{0};
    int64_t        diagTputQueueEmptyAfterPopCount{0};
    int64_t        diagTputPopWaitCount{0};
    int64_t        diagTputPopWaitTotalUs{0};
    int64_t        diagTputPopWaitMaxUs{0};
    int64_t        diagTputSyncWaitCount{0};
    int64_t        diagTputSyncWaitTotalUs{0};
    int64_t        diagTputSyncWaitMaxUs{0};
    int64_t        diagTputUpdateFrameCount{0};
    int64_t        diagTputUpdateFrameTotalUs{0};
    int64_t        diagTputUpdateFrameMaxUs{0};
    int            diagTputFirstSpeedPercent{0};
    int            diagTputLastSpeedPercent{0};
    int            diagTputSpeedChangeCount{0};
    // Drift sampling
    int64_t        diagTputDriftLastSampleUs{0};
    int64_t        diagTputLastSubmittedPtsForDrift{AV_NOPTS_VALUE};

    auto diagTputReset = [&](SessionId sid, SeekGeneration gen) {
        diagTputSid = sid; diagTputGen = gen; diagTputHasData = false;
        diagTputStartWallUs = 0;
        diagTputPoppedFrames = 0; diagTputSubmittedFrames = 0;
        diagTputSyncDroppedFrames = 0; diagTputStaleDiscardedFrames = 0;
        diagTputCancelledFrames = 0; diagTputHeldEntered = 0;
        diagTputFirstSubmittedPtsUs = AV_NOPTS_VALUE; diagTputLastSubmittedPtsUs = AV_NOPTS_VALUE;
        diagTputQueueSizeSum = 0; diagTputQueueSizeSamples = 0; diagTputQueueSizeMax = 0;
        diagTputQueueEmptyAfterPopCount = 0;
        diagTputPopWaitCount = 0; diagTputPopWaitTotalUs = 0; diagTputPopWaitMaxUs = 0;
        diagTputSyncWaitCount = 0; diagTputSyncWaitTotalUs = 0; diagTputSyncWaitMaxUs = 0;
        diagTputUpdateFrameCount = 0; diagTputUpdateFrameTotalUs = 0; diagTputUpdateFrameMaxUs = 0;
        diagTputFirstSpeedPercent = 0; diagTputLastSpeedPercent = 0; diagTputSpeedChangeCount = 0;
        diagTputDriftLastSampleUs = 0; diagTputLastSubmittedPtsForDrift = AV_NOPTS_VALUE;
    };

    auto diagTputEmit = [&](const char* trigger, int pendingAtEmit) {
        if (!diagTputHasData) return;
        int64_t wallUs = diagSteadyNowUs() - diagTputStartWallUs;
        double popFps = wallUs > 0 ? diagTputPoppedFrames * 1'000'000.0 / wallUs : -1.0;
        double submitFps = wallUs > 0 ? diagTputSubmittedFrames * 1'000'000.0 / wallUs : -1.0;
        int64_t mediaUs = (diagTputFirstSubmittedPtsUs != AV_NOPTS_VALUE && diagTputLastSubmittedPtsUs != AV_NOPTS_VALUE
                           && diagTputLastSubmittedPtsUs > diagTputFirstSubmittedPtsUs)
            ? diagTputLastSubmittedPtsUs - diagTputFirstSubmittedPtsUs : -1;
        double videoMediaRate = (mediaUs > 0 && wallUs > 0) ? (double)mediaUs / wallUs : -1.0;
        double queueAvg = diagTputQueueSizeSamples > 0
            ? (double)diagTputQueueSizeSum / diagTputQueueSizeSamples : -1.0;
        double popWaitAvgUs = diagTputPopWaitCount > 0
            ? (double)diagTputPopWaitTotalUs / diagTputPopWaitCount : -1.0;
        double syncWaitAvgUs = diagTputSyncWaitCount > 0
            ? (double)diagTputSyncWaitTotalUs / diagTputSyncWaitCount : -1.0;
        double updateFrameAvgUs = diagTputUpdateFrameCount > 0
            ? (double)diagTputUpdateFrameTotalUs / diagTputUpdateFrameCount : -1.0;
        int64_t closureCheck = diagTputSubmittedFrames + diagTputSyncDroppedFrames
            + diagPrerollAlignmentDropped + diagTputStaleDiscardedFrames
            + diagTputCancelledFrames + diagRendererNotReadyDroppedFrames
            + diagRendererRejectedFrames + diagRendererFailedFrames
            + pendingAtEmit;
        int64_t closureDelta = diagTputPoppedFrames - closureCheck;
        if (closureDelta != 0) {
            Logger::error(LogCategory::Video,
                "VIDEO_RENDER_CLOSURE_MISMATCH sid=%llu gen=%llu popped=%lld closure=%lld delta=%lld "
                "submitted=%lld syncDropped=%lld alignDropped=%lld stale=%lld cancelled=%lld pendingAtEmit=%lld",
                (unsigned long long)diagTputSid, (unsigned long long)diagTputGen,
                (long long)diagTputPoppedFrames, (long long)closureCheck, (long long)closureDelta,
                (long long)diagTputSubmittedFrames, (long long)diagTputSyncDroppedFrames,
                (long long)diagPrerollAlignmentDropped, (long long)diagTputStaleDiscardedFrames,
                (long long)diagTputCancelledFrames, (long long)pendingAtEmit);
        }
        Logger::info(LogCategory::Video,
            "VIDEO_RENDER_THROUGHPUT trigger=%s sid=%llu gen=%llu speedFirst=%d speedLast=%d speedChanges=%d popped=%lld submitted=%lld syncDropped=%lld prerollAlignDropped=%lld staleDiscarded=%lld cancelled=%lld heldEntered=%lld pendingAtEmit=%lld prerollWaitingHeld=%lld prerollReserved=%lld prerollConfirmed=%lld prerollConfirmFailed=%lld rendererNotReadyRetries=%lld rendererNotReadyDropped=%lld rendererRejected=%lld rendererFailed=%lld closureCheck=%lld closureDelta=%lld firstSubmittedPtsUs=%lld lastSubmittedPtsUs=%lld mediaDurationUs=%lld wallDurationUs=%lld popFps=%.2f submitFps=%.2f videoMediaRate=%.3f queueAvg=%.2f queueMax=%lld queueEmptyAfterPop=%lld popWaitCount=%lld popWaitTotalMs=%lld popWaitMaxUs=%lld syncWaitCount=%lld syncWaitTotalMs=%lld syncWaitMaxUs=%lld updateFrameCount=%lld updateFrameAvgUs=%.2f updateFrameMaxUs=%lld",
            trigger,
            (unsigned long long)diagTputSid, (unsigned long long)diagTputGen,
            diagTputFirstSpeedPercent, diagTputLastSpeedPercent, diagTputSpeedChangeCount,
            (long long)diagTputPoppedFrames, (long long)diagTputSubmittedFrames,
            (long long)diagTputSyncDroppedFrames, (long long)diagPrerollAlignmentDropped,
            (long long)diagTputStaleDiscardedFrames,
            (long long)diagTputCancelledFrames, (long long)diagTputHeldEntered, (long long)pendingAtEmit,
            (long long)diagPrerollWaitingHeld, (long long)diagPrerollReserved,
            (long long)diagPrerollConfirmed, (long long)diagPrerollConfirmFailed,
            (long long)diagRendererNotReadyRetries, (long long)diagRendererNotReadyDroppedFrames,
            (long long)diagRendererRejectedFrames, (long long)diagRendererFailedFrames,
            (long long)closureCheck, (long long)closureDelta,
            (long long)diagTputFirstSubmittedPtsUs, (long long)diagTputLastSubmittedPtsUs,
            (long long)mediaUs, (long long)wallUs,
            popFps, submitFps, videoMediaRate,
            queueAvg, (long long)diagTputQueueSizeMax, (long long)diagTputQueueEmptyAfterPopCount,
            (long long)diagTputPopWaitCount, (long long)(diagTputPopWaitTotalUs / 1000), (long long)diagTputPopWaitMaxUs,
            (long long)diagTputSyncWaitCount, (long long)(diagTputSyncWaitTotalUs / 1000), (long long)diagTputSyncWaitMaxUs,
            (long long)diagTputUpdateFrameCount, updateFrameAvgUs, (long long)diagTputUpdateFrameMaxUs);
        diagTputHasData = false;
    };

    auto emitRecoveryComplete = [&]() {
        Logger::info(LogCategory::Video,
            "VIDEO_SYNC_RECOVERY gen=%llu targetUs=%lld firstRenderPtsUs=%lld deltaToTargetUs=%lld firstAudioClockUs=%lld initialAvDiffUs=%lld maxBehindUs=%lld beforeTargetRendered=%d waited=%d waitedMs=%d dropped=%d noWait=%d rendered=%d recoveryFrames=%d recoveryMs=%lld complete=1",
            (unsigned long long)diagRenderGen, (long long)diagRenderTargetUs,
            (long long)diagFirstRenderPtsUs, (long long)(diagFirstRenderPtsUs != AV_NOPTS_VALUE && diagRenderTargetUs > 0 ? diagFirstRenderPtsUs - diagRenderTargetUs : 0),
            (long long)diagFirstAudioClockUs, (long long)(diagFirstRenderPtsUs != AV_NOPTS_VALUE ? diagFirstRenderPtsUs - diagFirstAudioClockUs : 0),
            (long long)diagMaxBehindUs, diagBeforeTargetRendered,
            diagWaitedFrames, diagWaitedTotalMs, diagDroppedLateFrames, diagRenderedNoWaitFrames, diagRenderedFrames,
            diagRecoveryFrames, (long long)frozenRecoveryMs);
    };

    auto emitRecoveryAbort = [&](const char* reason) {
        int64_t elapsedMs = recoveryStarted ? (diagSteadyNowUs() - recoveryStartSteadyUs) / 1000 : 0;
        Logger::info(LogCategory::Video,
            "VIDEO_SYNC_RECOVERY_ABORT gen=%llu targetUs=%lld reason=%s elapsedMs=%lld recoveryFrames=%d waited=%d dropped=%d noWait=%d rendered=%d",
            (unsigned long long)diagRenderGen, (long long)diagRenderTargetUs, reason, (long long)elapsedMs,
            diagRecoveryFrames, diagWaitedFrames, diagDroppedLateFrames, diagRenderedNoWaitFrames, diagRenderedFrames);
    };

    // ── AV-Gate-2A: pending target frame held by render thread ──
    struct PendingVideoFrame {
        VideoFrameItem item;
        bool prerollReserved{false};
        int64_t heldAtUs{0};
        int64_t notReadySinceUs{0};
        int notReadyRetries{0};
    };
    std::optional<PendingVideoFrame> pendingFrame;

    auto holdPendingFrame = [&](VideoFrameItem&& item, bool reserved,
                                 int64_t heldAtUs, int64_t notReadySinceUs,
                                 int retries) {
        PendingVideoFrame p;
        p.item = std::move(item);
        p.prerollReserved = reserved;
        p.heldAtUs = heldAtUs;
        p.notReadySinceUs = notReadySinceUs;
        p.notReadyRetries = retries;
        pendingFrame.emplace(std::move(p));
    };

    while (m_core->isSessionActive() && m_borrowedFormatCtx == mySessionAnchor) {
        if (m_playbackAbortRequested) break;
        if (m_core->isPaused()) { Sleep(10); continue; }

        VideoFrameItem item;
        bool processingPending = false;
        bool skipReserveAndSync = false;
        bool retryingReserved = false;
        int64_t retryNotReadySinceUs = 0;
        int retryNotReadyCount = 0;
        int64_t retryHeldAtUs = 0;
        int64_t processingHeldAtUs = 0;
        prerollReservedFrame = false;

        // Test hook: env PLAYER_TEST_HOLD_VIDEO_FRAME_MS=N holds gen=1 for N ms from first arrival
        static int testHoldMs = 0;
        static bool testHoldCfgRead = false;
        if (!testHoldCfgRead) {
            testHoldCfgRead = true;
            testHoldMs = qEnvironmentVariableIntValue("PLAYER_TEST_HOLD_VIDEO_FRAME_MS");
            Logger::info(LogCategory::Video, "VIDEO_TEST_HOLD_CONFIG holdMs=%d\n", testHoldMs);
        }

        static int64_t testHoldDeadlineUs = -1;
        static bool testHoldConsumed = false;

        // ── Pending frame: cancel check before anything else ──
        bool itemReady = false;
        if (pendingFrame.has_value()) {
            if (m_playbackAbortRequested) {
                diagTputCancelledFrames++;
                Logger::info(LogCategory::Video, "VIDEO_PREROLL_FRAME_CANCELLED reason=stop gen=%llu\n",
                    (unsigned long long)pendingFrame->item.generation);
                pendingFrame.reset(); break;
            }
            if (pendingFrame->item.sessionId != threadSid || pendingFrame->item.generation != m_core->currentSeekGeneration()) {
                const char* reason = pendingFrame->item.sessionId != threadSid ? "session_changed" : "new_generation";
                diagTputCancelledFrames++;
                Logger::info(LogCategory::Video, "VIDEO_PREROLL_FRAME_CANCELLED reason=%s gen=%llu\n",
                    reason, (unsigned long long)pendingFrame->item.generation);
                pendingFrame.reset(); continue;
            }
            // Check if AV Gate was cancelled (e.g., audio preroll overflow)
            if (pendingFrame->item.generation > 0 &&
                m_core->isPrerollGateCancelledFor(pendingFrame->item.sessionId, pendingFrame->item.generation)) {
                diagTputCancelledFrames++;
                Logger::info(LogCategory::Video,
                    "VIDEO_PREROLL_FRAME_CANCELLED reason=gate_cancelled gen=%llu\n",
                    (unsigned long long)pendingFrame->item.generation);
                pendingFrame.reset(); continue;
            }
            // ── P0: Reserved retry — must come before isAvPrerollActiveFor ──
            if (pendingFrame->prerollReserved) {
                if (!m_core->isPrerollGateSubmittingFor(
                        pendingFrame->item.sessionId, pendingFrame->item.generation)) {
                    diagTputCancelledFrames++;
                    pendingFrame.reset(); continue;
                }
                if (diagSteadyNowUs() - pendingFrame->notReadySinceUs > 2'000'000) {
                    diagTputCancelledFrames++;
                    m_core->cancelPrerollGateForSubmitFailure(
                        pendingFrame->item.sessionId, pendingFrame->item.generation,
                        "renderer_not_ready_timeout");
                    pendingFrame.reset(); continue;
                }
                // Move out item, preserve retry metadata
                item = std::move(pendingFrame->item);
                prerollReservedFrame = true;
                processingPending = true;
                processingHeldAtUs = pendingFrame->heldAtUs;
                retryingReserved = true;
                retryNotReadySinceUs = pendingFrame->notReadySinceUs;
                retryNotReadyCount  = pendingFrame->notReadyRetries;
                retryHeldAtUs       = pendingFrame->heldAtUs;
                pendingFrame.reset();
                skipReserveAndSync = true;
                itemReady = true;
            }
            // ── 2D-2B: Reserve attempt on pending frame ──
            else if (pendingFrame->item.generation > 0 &&
                m_core->isAvPrerollActiveFor(pendingFrame->item.sessionId, pendingFrame->item.generation)) {
                // Extract PTS from pending frame's AVFrame
                int64_t pendingPts = AV_NOPTS_VALUE;
                if (pendingFrame->item.frame) {
                    pendingPts = pendingFrame->item.frame->best_effort_timestamp;
                    if (pendingPts == AV_NOPTS_VALUE) pendingPts = pendingFrame->item.frame->pts;
                    if (pendingPts == AV_NOPTS_VALUE) pendingPts = pendingFrame->item.frame->pkt_dts;
                }
                const int64_t pendingPtsUs = framePtsToUs(pendingPts);
                if (pendingPtsUs == AV_NOPTS_VALUE) {
                    diagTputCancelledFrames++;
                    Logger::info(LogCategory::Video,
                        "VIDEO_PREROLL_FRAME_CANCELLED reason=invalid_pts_before_reserve gen=%llu\n",
                        (unsigned long long)pendingFrame->item.generation);
                    pendingFrame.reset(); continue;
                }
                auto d = m_core->tryReservePrerollFirstVideo(
                    pendingFrame->item.sessionId, pendingFrame->item.generation, pendingPtsUs);
                switch (d.result) {
                case ReserveResult::Reserved:
                    diagPrerollReserved++;
                    processingHeldAtUs = pendingFrame->heldAtUs;
                    item = std::move(pendingFrame->item);
                    pendingFrame.reset();
                    prerollReservedFrame = true;
                    itemReady = true;
                    processingPending = true;
                    break;
                case ReserveResult::TooEarly:
                    diagPrerollAlignmentDropped++;
                    pendingFrame.reset();
                    continue;
                case ReserveResult::CancelledOrStale:
                case ReserveResult::AudioUnavailable:
                case ReserveResult::AlreadySubmitting:
                    diagTputCancelledFrames++;
                    pendingFrame.reset();
                    continue;
                case ReserveResult::Bypassed:
                    // Gate Bypassed — release pending frame, go normal audio master
                    processingHeldAtUs = pendingFrame->heldAtUs;
                    item = std::move(pendingFrame->item);
                    pendingFrame.reset();
                    itemReady = true;
                    processingPending = true;
                    break; // fall through to normal submit
                case ReserveResult::Waiting:
                    Sleep(10); continue;
                case ReserveResult::AlreadyCommitted:
                    break; // fall through to normal clock release
                }
            }
            if (!itemReady) {
            auto clockSnap = m_audioOutput ? m_audioOutput->playbackClock() : AudioClockSnapshot{};
            bool clockValid = clockSnap.valid && clockSnap.sessionId == threadSid && clockSnap.generation == m_core->currentSeekGeneration();
            bool testStillHold = (testHoldMs > 0 && pendingFrame->item.generation == 1 &&
                !testHoldConsumed && testHoldDeadlineUs > 0 && diagSteadyNowUs() < testHoldDeadlineUs);
            if (clockValid && !testStillHold) {
                if (!testHoldConsumed && pendingFrame->item.generation == 1 && testHoldDeadlineUs > 0) {
                    testHoldConsumed = true;
                    Logger::info(LogCategory::Video, "VIDEO_TEST_HOLD_RELEASE gen=1\n");
                }
                item = std::move(pendingFrame->item);
                pendingFrame.reset();
                processingPending = true;
                processingHeldAtUs = pendingFrame->heldAtUs;
                itemReady = true;
            } else {
                if (m_core->seekTransitionActive()) { Sleep(10); continue; }
                Sleep(10); continue;
            }
            } // !itemReady
        } else if (!m_core->seekTransitionActive()) {
            // QUEUE_STALL: frame pop
            {
                auto t0 = std::chrono::steady_clock::now();
                auto popResult = m_core->videoFrameQueue().pop(item);
                int64_t elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                int64_t elapsed = elapsedUs / 1000;
                if (popResult == QueuePopResult::Data) {
                    // ── Throughput: gen-switch on item identity BEFORE any counting ──
                    if (!diagTputHasData ||
                        item.sessionId != diagTputSid ||
                        item.generation != diagTputGen) {
                        // Close any old-gen pending frame before emitting summary
                        int pendingAtEmit = 0;
                        if (pendingFrame.has_value() &&
                            pendingFrame->item.generation == diagTputGen &&
                            pendingFrame->item.sessionId == diagTputSid) {
                            pendingAtEmit = 1;
                        }
                        if (diagTputHasData) {
                            diagTputEmit("generation_changed", pendingAtEmit);
                            // Diagnostic: capture render context when gen switch produced non-zero closure
                            int64_t c = diagTputSubmittedFrames + diagTputSyncDroppedFrames
                                + diagPrerollAlignmentDropped + diagTputStaleDiscardedFrames
                                + diagTputCancelledFrames + pendingAtEmit;
                            int64_t d = diagTputPoppedFrames - c;
                            if (d != 0) {
                                Logger::error(LogCategory::Video,
                                    "VIDEO_RENDER_CLOSURE_CONTEXT oldSid=%llu oldGen=%llu "
                                    "newItemSid=%llu newItemGen=%llu "
                                    "pendingValid=%d pendingSid=%llu pendingGen=%llu "
                                    "processingPending=%d delta=%lld",
                                    (unsigned long long)diagTputSid, (unsigned long long)diagTputGen,
                                    (unsigned long long)item.sessionId, (unsigned long long)item.generation,
                                    (int)pendingFrame.has_value(),
                                    (unsigned long long)(pendingFrame.has_value() ? pendingFrame->item.sessionId : 0),
                                    (unsigned long long)(pendingFrame.has_value() ? pendingFrame->item.generation : 0),
                                    (int)processingPending, (long long)d);
                            }
                        }
                        diagTputReset(item.sessionId, item.generation);
                        diagTputHasData = true;
                        diagTputStartWallUs = diagSteadyNowUs();
                        // 2D-2B counters — reset with throughput gen switch
                        diagPrerollWaitingHeld = 0;
                        diagPrerollAlignmentDropped = 0;
                        diagPrerollReserved = 0;
                        diagPrerollConfirmed = 0;
                        diagPrerollConfirmFailed = 0;
                        diagRendererNotReadyRetries = 0;
                        diagRendererNotReadyDroppedFrames = 0;
                        diagRendererRejectedFrames = 0;
                        diagRendererFailedFrames = 0;
                        diagSubmitSid = 0;
                        diagSubmitGen = 0;
                    }
                    if (item.frame) {
                        diagTputPoppedFrames++;
                        diagTputPopWaitCount++;
                        diagTputPopWaitTotalUs += elapsedUs;
                        if (elapsedUs > diagTputPopWaitMaxUs) diagTputPopWaitMaxUs = elapsedUs;
                        // Queue sampling
                        int qs = m_core->videoFrameQueue().size();
                        diagTputQueueSizeSum += qs; diagTputQueueSizeSamples++;
                        if (qs > diagTputQueueSizeMax) diagTputQueueSizeMax = qs;
                        if (qs == 0) diagTputQueueEmptyAfterPopCount++;
                    }
                }
                uint64_t curGen = m_core->currentSeekGeneration();
                if (curGen != diagStallGen) { diagStallGen = curGen; diagStallWindowEndUs = diagSteadyNowUs() + 2'000'000; diagFramePopStalls = 0; }
                bool inRecovery = (diagStallWindowEndUs > 0) && (diagSteadyNowUs() < diagStallWindowEndUs) && !m_core->seekTransitionActive();
                if (elapsed > 50 && inRecovery && diagFramePopStalls++ < 3) Logger::warn(LogCategory::Video,
                    "QUEUE_STALL queue=videoFrame op=pop dur=%lld gen=%llu", (long long)elapsed, (unsigned long long)curGen);
                if (popResult == QueuePopResult::Aborted) break;
            }
            if (item.frame) itemReady = true;
        }

        if (!itemReady) {
            if (m_core->seekTransitionActive()) { Sleep(10); continue; }
            continue;
        }

        if (m_borrowedFormatCtx != mySessionAnchor) break;

        // ── Validate frame identity (before any processing) ──
        const SeekGeneration currentGen = m_core->currentSeekGeneration();

        // Throughput: track speed changes
        {
            int curSpd = m_speedPercent.load(std::memory_order_relaxed);
            if (diagTputFirstSpeedPercent == 0) diagTputFirstSpeedPercent = curSpd;
            if (diagTputLastSpeedPercent != 0 && curSpd != diagTputLastSpeedPercent)
                diagTputSpeedChangeCount++;
            diagTputLastSpeedPercent = curSpd;
        }

        if (item.sessionId != threadSid || item.generation != currentGen) {
            diagTputStaleDiscardedFrames++;
            static uint64_t staleFrameGen = 0; static int staleFrameCount = 0;
            if (item.generation != staleFrameGen) {
                if (staleFrameCount > 0) Logger::info(LogCategory::Video,
                    "VIDEO_FRAME_STALE_DROP_SUMMARY gen=%llu count=%d", (unsigned long long)staleFrameGen, staleFrameCount);
                staleFrameGen = item.generation; staleFrameCount = 0;
            }
            if (++staleFrameCount == 1) Logger::info(LogCategory::Video,
                "VIDEO_FRAME_STALE_DROP itemGen=%llu curGen=%llu", (unsigned long long)item.generation, (unsigned long long)currentGen);
            continue;
        }

        // Flush item — signal EOF after identity validation
        if (item.kind == FrameItemKind::Flush) {
            QMetaObject::invokeMethod(this, [this, threadSid]() {
                onPlaybackEOF(threadSid);
            }, Qt::QueuedConnection);
            continue;
        }

        // ── Gate cancellation check: reject frames from already-cancelled transactions ──
        // Prevents frames from entering pending hold for a Gate that audio has already failed.
        if (item.generation > 0 &&
            m_core->isPrerollGateCancelledFor(item.sessionId, item.generation)) {
            diagTputCancelledFrames++;
            Logger::info(LogCategory::Video,
                "VIDEO_PREROLL_FRAME_CANCELLED reason=gate_cancelled_before_hold gen=%llu\n",
                (unsigned long long)item.generation);
            continue;
        }

        IVideoRenderer* renderItem = m_renderItem;
        AVFrame* videoFrame = item.frame;

        auto renderFrame = [&]() -> VideoSubmitResult {
            if (!renderItem) return VideoSubmitResult::NotReady;
#ifdef HAHA_ENABLE_D3D11_NATIVE
            if (item.storage == VideoFrameStorage::D3D11Native) {
                // Validity checks
                if (!videoFrame || videoFrame->format != AV_PIX_FMT_D3D11 ||
                    !videoFrame->data[0]) {
                    return VideoSubmitResult::Failed;
                }
                ID3D11Texture2D* tex = (ID3D11Texture2D*)(intptr_t)videoFrame->data[0];
                uint32_t slice = (uint32_t)(intptr_t)videoFrame->data[1];

                D3D11_TEXTURE2D_DESC desc{};
                tex->GetDesc(&desc);
                if (slice >= desc.ArraySize)
                    return VideoSubmitResult::Failed;

                // PTS: reuse the shared framePtsToUs lambda (avoids duplicate timebase logic)
                int64_t rawPts = videoFrame->best_effort_timestamp;
                if (rawPts == AV_NOPTS_VALUE) rawPts = videoFrame->pts;
                if (rawPts == AV_NOPTS_VALUE) rawPts = videoFrame->pkt_dts;
                const int64_t ptsUs = framePtsToUs(rawPts);

                D3D11VideoFrameView view;
                view.frame         = videoFrame;
                view.texture       = tex;
                view.arraySlice    = slice;
                view.textureFormat = desc.Format;  // NV12 or P010 from GetDesc()
                view.width         = videoFrame->width;
                view.height        = videoFrame->height;
                view.ptsUs         = ptsUs;
                return renderItem->updateFrameD3D11(view);
            }
#endif
            bool isNV = (videoFrame->format == AV_PIX_FMT_NV12 || (int)videoFrame->format == 158);
            if (isNV)
                return renderItem->updateFrameNV12(videoFrame->width, videoFrame->height,
                    videoFrame->data[0], videoFrame->linesize[0],
                    videoFrame->data[1], videoFrame->linesize[1]);
            else if (videoFrame->format == AV_PIX_FMT_YUV420P)
                return renderItem->updateFrame(videoFrame->width, videoFrame->height,
                    videoFrame->data[0], videoFrame->data[1], videoFrame->data[2],
                    videoFrame->linesize[0], videoFrame->linesize[1]);
            return VideoSubmitResult::UnsupportedFormat;
        };

        int64_t vPts = videoFrame->best_effort_timestamp;
        if (vPts == AV_NOPTS_VALUE) vPts = videoFrame->pts;
        if (vPts == AV_NOPTS_VALUE) vPts = videoFrame->pkt_dts;

        if (vPts == AV_NOPTS_VALUE) {
            // 2D-2B: seek-gen frames with invalid PTS must not bypass Gate
            if (item.generation > 0 &&
                m_core->isAvPrerollActiveFor(item.sessionId, item.generation)) {
                diagTputCancelledFrames++;
                Logger::info(LogCategory::Video,
                    "VIDEO_PREROLL_FRAME_CANCELLED reason=invalid_pts_before_reserve gen=%llu\n",
                    (unsigned long long)item.generation);
                continue;
            }
            // gen=0 or path disabled: preserve old behavior
            if (processingPending) Logger::info(LogCategory::Video,
                "VIDEO_PREROLL_FRAME_CANCELLED reason=invalid_pts gen=%llu\n",
                (unsigned long long)item.generation);
            processingPending = false;
            (void)renderFrame();
            continue;
        }

        // ── 2D-2B: Reserve attempt on new frame ──
        if (!skipReserveAndSync && item.generation > 0 &&
            m_core->isAvPrerollActiveFor(item.sessionId, item.generation)) {
            const int64_t ptsUs = framePtsToUs(vPts);
            auto d = m_core->tryReservePrerollFirstVideo(item.sessionId, item.generation, ptsUs);
            switch (d.result) {
            case ReserveResult::Reserved:
                diagPrerollReserved++;
                prerollReservedFrame = true;
                break; // skip clock, go to submit
            case ReserveResult::TooEarly:
                diagPrerollAlignmentDropped++;
                continue;
            case ReserveResult::Waiting:
                if (!pendingFrame.has_value()) {
                    diagPrerollWaitingHeld++;
                    diagTputHeldEntered++;
                    holdPendingFrame(std::move(item), false, diagSteadyNowUs(), 0, 0);
                    Logger::info(LogCategory::Video,
                        "VIDEO_PREROLL_FRAME_HELD reason=gate_waiting gen=%llu ptsUs=%lld\n",
                        (unsigned long long)item.generation, (long long)ptsUs);
                }
                continue;
            case ReserveResult::CancelledOrStale:
            case ReserveResult::AudioUnavailable:
            case ReserveResult::AlreadySubmitting:
                diagTputCancelledFrames++;
                continue;
            case ReserveResult::Bypassed:
                // Gate Bypassed — keep frame, go normal audio master
                break; // fall through to normal audio clock path below
            case ReserveResult::AlreadyCommitted:
                break; // fall through to normal clock path
            }
        }

        // ── Audio clock sync (skipped for Reserved retry frames) ──
        AudioClockSnapshot clockSnap{};
        bool clockValid = false;
        double audioClock = 0.0;
        double diff = 0.0;
        bool inRecovery = false;
        if (!skipReserveAndSync) {
            // clock sync logic follows

        if (!prerollReservedFrame) {
        clockSnap = m_audioOutput ? m_audioOutput->playbackClock() : AudioClockSnapshot{};
        // Validate snapshot matches current session/generation (currentGen captured above)
        clockValid = clockSnap.valid
            && clockSnap.sessionId == threadSid
            && clockSnap.generation == currentGen;
        audioClock = clockValid ? clockSnap.mediaPtsUs / 1'000'000.0 : 0.0;
        diff = (vPts * m_videoTimeBase) - audioClock;
        // Test hook: arm on first gen=1 frame, hold until deadline
        bool forceHold = false;
        if (testHoldMs > 0 && item.generation == 1 && !testHoldConsumed) {
            if (testHoldDeadlineUs < 0) {
                testHoldDeadlineUs = diagSteadyNowUs() + testHoldMs * 1000LL;
                Logger::info(LogCategory::Video, "VIDEO_TEST_HOLD_ARMED gen=1 holdMs=%d deadlineUs=%lld\n",
                    testHoldMs, (long long)testHoldDeadlineUs);
            }
            if (diagSteadyNowUs() < testHoldDeadlineUs) forceHold = true;
        }
        if ((!clockValid || forceHold) && vPts != AV_NOPTS_VALUE) {
            if (item.generation > 0 && !pendingFrame.has_value()) {
                diagTputHeldEntered++;
                Logger::info(LogCategory::Video,
                    "VIDEO_PREROLL_FRAME_HELD gen=%llu ptsUs=%lld reason=clock_invalid",
                    (unsigned long long)item.generation,
                    (long long)(vPts != AV_NOPTS_VALUE ? (int64_t)(vPts * diagVideoTimeBase * AV_TIME_BASE) : 0));
                holdPendingFrame(std::move(item), false, diagSteadyNowUs(), 0, 0);
            }
            Sleep(10); continue;
        }

        // AV sync stable tracking per seek cycle
        if (currentGen > 0 && currentGen != m_lastSyncLoggedEpoch) {
            m_lastSyncLoggedEpoch = currentGen;
            m_syncStableCount = 0;
            m_syncStableReported = false;
            m_syncInitialDiff = diff;
            m_syncMaxAbsDiff = (diff < 0 ? -diff : diff);
            m_syncFrames = 0;
        }

        // ── Diagnostics: generation transition ──
        if (currentGen != diagRenderGen) {
            // Throughput gen switch is handled in pop block using item.sid/gen
            if (recoveryStarted && !recoveryCompleted) emitRecoveryAbort("generation_changed");
            diagRenderGen = currentGen;
            // Only generations > 0 with a known target are eligible for recovery stats
            int64_t targetUs = 0;
            recoveryEligible = (currentGen > 0) && m_core->seekTargetFor(threadSid, currentGen, targetUs);
            diagRenderTargetUs = recoveryEligible ? targetUs : 0;
            diagFirstRenderForGen = false;
            diagFirstRenderPtsUs = 0;
            diagFirstAudioClockUs = 0;
            diagBeforeTargetRendered = 0;
            diagWaitedFrames = 0; diagWaitedTotalMs = 0;
            diagDroppedLateFrames = 0;
            diagRenderedNoWaitFrames = 0;
            diagRenderedFrames = 0;
            diagMaxBehindUs = 0;
            diagRecoveryFrames = 0;
            recoveryStarted = false;
            recoveryCompleted = false;
            recoveryStartSteadyUs = 0;
            frozenRecoveryMs = 0;
        }
        // Per-frame diagnostics
        {
            const int64_t vPtsUs = (vPts != AV_NOPTS_VALUE) ? (int64_t)(vPts * diagVideoTimeBase * AV_TIME_BASE) : (int64_t)AV_NOPTS_VALUE;
            const int64_t audioClockUs = (int64_t)(audioClock * AV_TIME_BASE);
            if (!diagFirstRenderForGen) {
                diagFirstRenderForGen = true;
                diagFirstRenderPtsUs = vPtsUs;
                diagFirstAudioClockUs = audioClockUs;
                // Recovery window starts only for valid seek generations
                if (recoveryEligible) {
                    recoveryStarted = true;
                    recoveryCompleted = false;
                    recoveryStartSteadyUs = diagSteadyNowUs();
                    frozenRecoveryMs = 0;
                }
            }
            if (vPtsUs != AV_NOPTS_VALUE && diagRenderTargetUs > 0) {
                if (vPtsUs < diagRenderTargetUs) ++diagBeforeTargetRendered;
                int64_t behindUs = diagRenderTargetUs - vPtsUs;
                if (behindUs > diagMaxBehindUs) diagMaxBehindUs = behindUs;
            }
        }

        if (m_lastSyncLoggedEpoch > 0 && !m_syncStableReported) {
            m_syncFrames++;
            double absD = diff < 0 ? -diff : diff;
            if (absD > m_syncMaxAbsDiff) m_syncMaxAbsDiff = absD;
            if (absD <= 0.5) {
                m_syncStableCount++;
                if (m_syncStableCount >= 10) {
                    m_syncStableReported = true;
                    Logger::info(LogCategory::Video,
                        "AV_SYNC_STABLE seekEpoch=%llu initialDiff=%.3f maxDiff=%.3f frames=%d stableDiff=%.3f",
                        (unsigned long long)currentGen, m_syncInitialDiff, m_syncMaxAbsDiff, m_syncFrames, diff);
                    // Freeze recovery window
                    if (recoveryStarted && !recoveryCompleted) {
                        recoveryCompleted = true;
                        frozenRecoveryMs = (diagSteadyNowUs() - recoveryStartSteadyUs) / 1000;
                        emitRecoveryComplete();
                    }
                }
            } else {
                m_syncStableCount = 0;
            }
            if (!m_syncStableReported && m_syncFrames >= 150) {
                m_syncStableReported = true;
                Logger::warn(LogCategory::Video,
                    "AV_SYNC_NOT_STABLE seekEpoch=%llu initialDiff=%.3f maxDiff=%.3f frames=%d finalDiff=%.3f",
                    (unsigned long long)currentGen, m_syncInitialDiff, m_syncMaxAbsDiff, m_syncFrames, diff);
                // Freeze recovery window (even though not stable)
                if (recoveryStarted && !recoveryCompleted) {
                    recoveryCompleted = true;
                    frozenRecoveryMs = (diagSteadyNowUs() - recoveryStartSteadyUs) / 1000;
                    emitRecoveryComplete();
                }
            }
        }

        int currentSecond = clockValid ? (int)(clockSnap.mediaPtsUs / 1'000'000) : 0;
        if (currentSecond != m_lastReportedSecond && clockValid) { emit positionChanged(currentSecond); m_lastReportedSecond = currentSecond; }

        // ── Audio Master sync (skipped by Reserved first frame) ──
        inRecovery = recoveryStarted && !recoveryCompleted;
        double spd = (clockSnap.speedPercent > 0) ? clockSnap.speedPercent / 100.0 : 1.0;

        // ── Sliced sync wait: media-us → wall-us conversion per Audio Clock speed ──
        static constexpr int64_t kVideoEarlyToleranceUs = 5000;
        static constexpr int64_t kMaxSliceUs = 80000;

        enum class SyncWaitOutcome { CaughtUp, Aborted, Paused, SeekTransition, IdentityChanged, ClockUnavailable };
        SyncWaitOutcome waitOutcome = SyncWaitOutcome::CaughtUp;
        bool waited = false;
        int64_t frameActualWaitUs = 0;
        int64_t frameWaitSlices = 0;

        {
            const int64_t vPtsUs = (vPts != AV_NOPTS_VALUE)
                ? (int64_t)(vPts * diagVideoTimeBase * AV_TIME_BASE) : (int64_t)AV_NOPTS_VALUE;

            if (vPtsUs != AV_NOPTS_VALUE && clockValid) {
                const int64_t diffUs = vPtsUs - clockSnap.mediaPtsUs;

                if (diffUs > kVideoEarlyToleranceUs) {
                    const uint64_t expectedSid = item.sessionId;
                    const SeekGeneration expectedGen = item.generation;

                    while (true) {
                        // Check exit conditions each slice
                        if (m_playbackAbortRequested) { waitOutcome = SyncWaitOutcome::Aborted; break; }
                        if (m_core->isPaused())          { waitOutcome = SyncWaitOutcome::Paused;  break; }
                        if (m_core->seekTransitionActive()) { waitOutcome = SyncWaitOutcome::SeekTransition; break; }
                        if (m_core->currentSeekGeneration() != expectedGen ||
                            m_core->currentSession() != expectedSid) { waitOutcome = SyncWaitOutcome::IdentityChanged; break; }

                        // Read latest Audio Clock
                        auto cs = m_audioOutput ? m_audioOutput->playbackClock() : AudioClockSnapshot{};
                        if (!cs.valid || cs.sessionId != expectedSid || cs.generation != expectedGen) {
                            waitOutcome = SyncWaitOutcome::ClockUnavailable; break;
                        }

                        const int64_t curDiffUs = vPtsUs - cs.mediaPtsUs;
                        if (curDiffUs <= kVideoEarlyToleranceUs) break; // CaughtUp

                    const int spdPct = cs.speedPercent;
                    if (spdPct <= 0) { waitOutcome = SyncWaitOutcome::ClockUnavailable; break; }

                    // Overflow-safe: only multiply when diffUs fits in a single max slice
                    int64_t sliceUs = kMaxSliceUs;
                    const int64_t mediaCoveredByMaxSliceUs = (kMaxSliceUs * spdPct + 99) / 100;
                    if (curDiffUs < mediaCoveredByMaxSliceUs) {
                        sliceUs = (curDiffUs * 100 + spdPct - 1) / spdPct;
                    }
                    const DWORD sleepMs = static_cast<DWORD>(std::max<int64_t>(1, (sliceUs + 999) / 1000));

                    auto t0 = std::chrono::steady_clock::now();
                    Sleep(sleepMs);
                    int64_t elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0).count();
                    frameActualWaitUs += elapsedUs;
                    frameWaitSlices++;
                }

                waited = (waitOutcome == SyncWaitOutcome::CaughtUp && frameWaitSlices > 0);
            }
            }
        }

        // Settle wait diagnostics BEFORE processing outcome
        if (frameWaitSlices > 0) {
            diagTputSyncWaitCount++;
            diagTputSyncWaitTotalUs += frameActualWaitUs;
            if (frameActualWaitUs > diagTputSyncWaitMaxUs) diagTputSyncWaitMaxUs = frameActualWaitUs;
            if (inRecovery) { diagWaitedFrames++; diagWaitedTotalMs += (int)(frameActualWaitUs / 1000); }
        }

        // Process non-caught-up outcomes
        if (waitOutcome == SyncWaitOutcome::Aborted) {
            diagTputCancelledFrames++;
            m_playbackAbortRequested = true;
            continue;
        }
        if (waitOutcome == SyncWaitOutcome::Paused ||
            waitOutcome == SyncWaitOutcome::ClockUnavailable) {
            if (!pendingFrame.has_value()) {
                diagTputHeldEntered++;
                holdPendingFrame(std::move(item), false, diagSteadyNowUs(), 0, 0);
            } else {
                diagTputCancelledFrames++;
            }
            continue;
        }
        if (waitOutcome == SyncWaitOutcome::SeekTransition ||
            waitOutcome == SyncWaitOutcome::IdentityChanged) {
            diagTputCancelledFrames++;
            continue;
        }

        // ── Drop / noWait branches (unchanged, only reachable when not waited) ──
        if (!waited && diff < -(0.1 * spd) && m_core->videoFrameQueue().size() > 0) {
            diagTputSyncDroppedFrames++;
            if (inRecovery) { diagDroppedLateFrames++; diagRecoveryFrames++; }
            if (processingPending) Logger::info(LogCategory::Video,
                "VIDEO_PREROLL_FRAME_CANCELLED reason=sync_drop gen=%llu\n",
                (unsigned long long)item.generation);
            processingPending = false; continue;
        }
        if (!waited && diff <= 0.005) {
            if (inRecovery) diagRenderedNoWaitFrames++;
        }
        } // !prerollReservedFrame (clock + sync block)

        // Second validation: re-check generation (ALL frames)
        if (item.sessionId != threadSid || item.generation != m_core->currentSeekGeneration()) {
            diagTputCancelledFrames++;
            if (processingPending) Logger::info(LogCategory::Video,
                "VIDEO_PREROLL_FRAME_CANCELLED reason=generation_changed gen=%llu\n",
                (unsigned long long)item.generation);
            processingPending = false; continue;
        }

        // ── Reserved frame: Gate cancel re-check before renderFrame ──
        if (prerollReservedFrame &&
            m_core->isPrerollGateCancelledFor(item.sessionId, item.generation)) {
            diagTputCancelledFrames++;
            Logger::info(LogCategory::Video,
                "VIDEO_PREROLL_FRAME_CANCELLED reason=gate_cancelled_after_reserve gen=%llu\n",
                (unsigned long long)item.generation);
            continue;
        }

        } // !skipReserveAndSync

        if (inRecovery) { diagRenderedFrames++; diagRecoveryFrames++; }

        // ── Render with submit result ──
        VideoSubmitResult submitResult = VideoSubmitResult::Failed;
        {
            auto tRender0 = std::chrono::steady_clock::now();
            submitResult = renderFrame();
            int64_t renderUs = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - tRender0).count();
            diagTputUpdateFrameCount++;
            diagTputUpdateFrameTotalUs += renderUs;
            if (renderUs > diagTputUpdateFrameMaxUs) diagTputUpdateFrameMaxUs = renderUs;
        }

        // ── Dispatch on submit result ──
        bool fatalVideoOutput = false;
        switch (submitResult) {
        case VideoSubmitResult::NotReady:
            if (prerollReservedFrame) {
                const int64_t nowUs = diagSteadyNowUs();
                const int64_t heldStartUs =
                    retryingReserved
                        ? retryHeldAtUs
                        : ((processingPending && processingHeldAtUs > 0)
                               ? processingHeldAtUs
                               : nowUs);
                holdPendingFrame(std::move(item), true,
                    heldStartUs,
                    retryingReserved ? retryNotReadySinceUs : nowUs,
                    retryingReserved ? retryNotReadyCount + 1 : 1);
                prerollReservedFrame = false;
                processingPending = false;
                retryingReserved = false;
                diagRendererNotReadyRetries++;
                Sleep(10);
                continue;
            }
            diagRendererNotReadyDroppedFrames++;
            continue;

        case VideoSubmitResult::DeviceLost:
            if (prerollReservedFrame) {
                prerollReservedFrame = false;
                m_core->cancelPrerollGateForSubmitFailure(
                    item.sessionId, item.generation, "device_lost");
            }
            diagRendererFailedFrames++;
            processingPending = false;
            QMetaObject::invokeMethod(this, [this]() { stopPlayVod(); }, Qt::QueuedConnection);
            fatalVideoOutput = true;
            break;

        case VideoSubmitResult::Failed:
            if (prerollReservedFrame) {
                prerollReservedFrame = false;
                m_core->cancelPrerollGateForSubmitFailure(
                    item.sessionId, item.generation, "present_failed");
            }
            diagRendererFailedFrames++;
            continue;

        case VideoSubmitResult::UnsupportedFormat:
            if (prerollReservedFrame) {
                prerollReservedFrame = false;
                m_core->cancelPrerollGateForSubmitFailure(
                    item.sessionId, item.generation, "unsupported_format");
            }
            diagRendererRejectedFrames++;
            continue;

        case VideoSubmitResult::Presented:
        case VideoSubmitResult::Accepted:
            break;
        }
        if (fatalVideoOutput) break;

        // Only Presented/Accepted here — track submitted frame
        {
            if (!diagTputHasData) {
                diagTputReset(threadSid, currentGen);
                diagTputHasData = true;
                diagTputStartWallUs = diagSteadyNowUs();
            }
            diagTputSubmittedFrames++;
            int64_t submitPtsUs = (vPts != AV_NOPTS_VALUE) ? (int64_t)(vPts * diagVideoTimeBase * AV_TIME_BASE) : (int64_t)AV_NOPTS_VALUE;
            if (submitPtsUs != AV_NOPTS_VALUE) {
                if (diagTputFirstSubmittedPtsUs == AV_NOPTS_VALUE) diagTputFirstSubmittedPtsUs = submitPtsUs;
                diagTputLastSubmittedPtsUs = submitPtsUs;
                diagTputLastSubmittedPtsForDrift = submitPtsUs;
            }
        }

        // ── FIRST_SUBMIT: unified path for all frames (after renderFrame, before Confirm) ──
        if (item.generation > 0 &&
            (item.sessionId != diagSubmitSid || item.generation != diagSubmitGen)) {
            diagSubmitSid = item.sessionId;
            diagSubmitGen = item.generation;
            auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            int64_t vPtsUsDiag = (vPts != AV_NOPTS_VALUE) ? (int64_t)(vPts * diagVideoTimeBase * AV_TIME_BASE) : 0;
            Logger::info(LogCategory::Video,
                "SEEK_VIDEO_FIRST_SUBMIT sid=%llu gen=%llu ptsUs=%lld nowUs=%lld",
                (unsigned long long)threadSid, (unsigned long long)item.generation,
                (long long)vPtsUsDiag, (long long)nowUs);
        }

        // ── Reserved frame: Confirm after successful renderFrame ──
        if (prerollReservedFrame) {
            prerollReservedFrame = false;
            retryingReserved = false;
            bool confirmed = m_core->confirmPrerollFirstVideoSubmitted(
                item.sessionId, item.generation);
            if (confirmed) {
                diagPrerollConfirmed++;
            } else {
                diagPrerollConfirmFailed++;
                Logger::error(LogCategory::Video,
                    "VIDEO_PREROLL_CONFIRM_FAILED_AFTER_SUBMIT sid=%llu gen=%llu\n",
                    (unsigned long long)item.sessionId, (unsigned long long)item.generation);
                // Rollback guard: if Gate still Submitting after failed Confirm, cancel it
                if (m_core->isPrerollGateSubmittingFor(
                        item.sessionId, item.generation)) {
                    m_core->cancelPrerollGateForSubmitFailure(
                        item.sessionId, item.generation, "confirm_failed_after_submit");
                }
            }
        }
        // Drift sampling (~1Hz)
        if (clockValid && diagTputLastSubmittedPtsForDrift != AV_NOPTS_VALUE) {
            int64_t nowUs = diagSteadyNowUs();
            if (nowUs - diagTputDriftLastSampleUs >= 5'000'000) {
                diagTputDriftLastSampleUs = nowUs;
                int64_t driftDiffUs = diagTputLastSubmittedPtsForDrift - clockSnap.mediaPtsUs;
                Logger::info(LogCategory::Video,
                    "VIDEO_SYNC_DRIFT sid=%llu gen=%llu speed=%d diffUs=%lld audioClockUs=%lld lastSubmittedPtsUs=%lld queueSize=%d",
                    (unsigned long long)threadSid, (unsigned long long)currentGen,
                    clockSnap.speedPercent, (long long)driftDiffUs, (long long)clockSnap.mediaPtsUs,
                    (long long)diagTputLastSubmittedPtsForDrift, m_core->videoFrameQueue().size());
            }
        }
        if (processingPending) {
            int64_t heldMs = (diagSteadyNowUs() - processingHeldAtUs) / 1000;
            Logger::info(LogCategory::Video,
                "VIDEO_PREROLL_FRAME_SUBMITTED gen=%llu ptsUs=%lld heldMs=%lld",
                (unsigned long long)item.generation,
                (long long)(vPts != AV_NOPTS_VALUE ? (int64_t)(vPts * diagVideoTimeBase * AV_TIME_BASE) : 0),
                (long long)heldMs);
        }
        // VideoFrameItem destructor frees AVFrame at loop iteration end
    }
    if (pendingFrame.has_value()) {
        if (pendingFrame->prerollReserved) {
            m_core->cancelPrerollGateForSubmitFailure(
                pendingFrame->item.sessionId, pendingFrame->item.generation, "thread_exit");
        }
        diagTputCancelledFrames++;
        Logger::info(LogCategory::Video, "VIDEO_PREROLL_FRAME_CANCELLED reason=thread_exit gen=%llu\n",
            (unsigned long long)pendingFrame->item.generation);
        pendingFrame.reset();
    }
    if (recoveryStarted && !recoveryCompleted) emitRecoveryAbort("thread_exit");
    diagTputEmit("thread_exit", pendingFrame.has_value() ? 1 : 0);
    Logger::info(LogCategory::Video, "VIDEO_RENDER_THREAD_EXIT\n");
    qCDebug(lcVod) << "⏹️ [V-Render线程] 安全退出！";
}
