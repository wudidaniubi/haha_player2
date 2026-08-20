#include "VodController.h"
#include "PlayerCore.h"
#include "Logger.h"
#include <QDebug>
#include <atomic>
#ifdef HAHA_ENABLE_D3D11_NATIVE
#include <d3d11.h>
#include "D3D11Renderer.h"
#endif
extern "C" {
#include <libavutil/pixdesc.h>
}

Q_LOGGING_CATEGORY(lcVDec, "media.vdec")
#define lcVod lcVDec

void VodController::runVideoDecode()
{
    qCDebug(lcVod) << "▶️ [V-Decode线程] 已启动";

    AVCodecContext* myVCtx = m_videoCodecCtx;
    if (!myVCtx) return;

    SwsContext* toYuv420Ctx = nullptr;
    int toYuv420W = 0;
    AVFrame* frame = av_frame_alloc();

    // ── Pre-roll Gate: drop decoded frames with PTS < targetUs after seek ──
    uint64_t prerollSessionId{0};
    uint64_t prerollObservedGen{0};
    int64_t  prerollTargetUs{0};
    bool     prerollActive{false};
    int      prerollDroppedFrames{0};
    int      prerollInvalidPtsFrames{0};
    int64_t  prerollFirstDecodedPtsUs{AV_NOPTS_VALUE};
    int64_t  prerollLastDroppedPtsUs{AV_NOPTS_VALUE};
    // ── Per-stage seek timing ──
    int64_t  prerollDecodeStartWallUs{0};
    int      prerollEarlyDroppedFrames{0};
    int      prerollPostTransferDroppedFrames{0};
    int      prerollHwTransferFrames{0};
    int      prerollHwTransferFailedFrames{0};
    int64_t  prerollHwTransferTotalUs{0};
    int64_t  prerollSwscaleTotalUs{0};
    int64_t  prerollAcceptedHwTransferUs{0};
    int64_t  prerollAcceptedSwscaleUs{0};
    int64_t  diagNativeFrames{0};
    int64_t  diagCpuFallbackFrames{0};
    int64_t  diagProbeFrameConsumed{0};

    // ── Integer timebase + unified PTS helpers ──
    const AVRational prerollVideoTimeBase = m_borrowedFormatCtx && m_videoStreamIdx >= 0
        ? m_borrowedFormatCtx->streams[m_videoStreamIdx]->time_base
        : AVRational{1, 90000};

    auto prerollFrameTimestamp = [](const AVFrame* f) -> int64_t {
        if (f->best_effort_timestamp != AV_NOPTS_VALUE) return f->best_effort_timestamp;
        if (f->pts != AV_NOPTS_VALUE) return f->pts;
        return f->pkt_dts;
    };

    auto prerollFramePtsUs = [&](const AVFrame* f) -> int64_t {
        int64_t ts = prerollFrameTimestamp(f);
        if (ts == AV_NOPTS_VALUE) return AV_NOPTS_VALUE;
        return av_rescale_q(ts, prerollVideoTimeBase, AV_TIME_BASE_Q);
    };

    auto prerollIsBeforeTarget = [](int64_t ptsUs, int64_t targetUs) -> bool {
        return ptsUs != AV_NOPTS_VALUE && ptsUs < targetUs;
    };

    // ── Decoder Epoch: output identity (independent of Pre-roll Gate) ──
    SessionId      decoderEpochSid{0};
    SeekGeneration decoderEpochGen{0};
    bool           decoderEpochValid{false};
    SessionId      lastPacketSid{0};
    SeekGeneration lastPacketGen{0};
    bool           lastPacketIdentityValid{false};

    // QUEUE_STALL
    uint64_t diagStallGen = 0;
    int64_t  diagStallWindowEndUs = 0;
    int      diagFrameWaitStalls = 0, diagPktPopStalls = 0;

    // ── Throughput diagnostics (zero behavior change) ──
    SessionId      diagTputSid{0};
    SeekGeneration diagTputGen{0};
    bool           diagTputHasData{false};
    int64_t        diagTputDecodedFrames{0};
    int64_t        diagTputPushedFrames{0};
    int64_t        diagTputInvalidPtsFrames{0};
    int64_t        diagTputNonMonotonicPtsFrames{0};
    int64_t        diagTputFirstPtsUs{AV_NOPTS_VALUE};
    int64_t        diagTputLastPtsUs{AV_NOPTS_VALUE};
    int64_t        diagTputDecodeStartWallUs{0};
    int64_t        diagTputWaitQueueReadyCount{0};
    int64_t        diagTputWaitQueueSeekCount{0};
    int64_t        diagTputWaitQueueAbortCount{0};
    int64_t        diagTputWaitQueueTotalUs{0};
    int64_t        diagTputWaitQueueMaxUs{0};

    // ── Pipeline profile (steady-state only, no shared locks) ──
    constexpr int64_t kDecodeProfileDumpIntervalUs = 2'000'000;
    constexpr int    kDecodeProfileDumpFrameCount  = 120;
    struct DecodePipelineProfile {
        int64_t sendCalls{0}, sendOk{0}, sendEagain{0}, sendErrors{0};
        int64_t sendTotalUs{0};
        int64_t recvCalls{0}, recvFrames{0}, recvEagain{0}, recvEof{0}, recvErrors{0};
        int64_t recvTotalUs{0}, recvSuccessTotalUs{0};
        int64_t hwFrames{0}, hwFailures{0}, hwTotalUs{0}, hwMaxUs{0};
        int64_t swsFrames{0}, swsTotalUs{0}, swsMaxUs{0};
        int64_t prepareFrames{0}, prepareTotalUs{0}, prepareMaxUs{0};
        int64_t frameWaitCalls{0}, frameWaitBlocked{0}, frameWaitTotalUs{0}, frameWaitMaxUs{0};
        int64_t framePushCalls{0}, framePushTotalUs{0}, framePushMaxUs{0};
        int64_t framePipelineFrames{0}, framePipelineTotalUs{0}, framePipelineMaxUs{0};
        int64_t pktPopCalls{0}, pktPopTotalUs{0}, pktPopMaxUs{0};
        int64_t lastDumpUs{0};
        int     steadyFramesSinceDump{0};

        void reset(int64_t nowUs) {
            *this = DecodePipelineProfile{};
            lastDumpUs = nowUs;
        }
    } profile;

    auto profileEmit = [&](int64_t nowUs) {
        const int64_t windowUs = nowUs - profile.lastDumpUs;
        if (windowUs <= 0) return;
        Logger::info(LogCategory::Video,
            "VIDEO_PIPELINE_PROFILE windowMs=%lld "
            "sendCalls=%lld sendOk=%lld sendEagain=%lld sendErrors=%lld sendAvgUs=%.1f "
            "recvCalls=%lld recvFrames=%lld recvEagain=%lld recvEof=%lld recvErrors=%lld recvCallAvgUs=%.1f recvFrameAvgUs=%.1f "
            "hwFrames=%lld hwFail=%lld hwAvgUs=%.1f hwMaxUs=%lld "
            "swsFrames=%lld swsAvgUs=%.1f swsMaxUs=%lld "
            "prepareFrames=%lld prepareAvgUs=%.1f prepareMaxUs=%lld "
            "frameWaitCalls=%lld frameWaitBlocked=%lld frameWaitAvgUs=%.1f frameWaitMaxUs=%lld "
            "framePushAvgUs=%.1f framePushMaxUs=%lld "
            "pktPopCalls=%lld pktPopAvgUs=%.1f pktPopMaxUs=%lld "
            "framePipelineFrames=%lld framePipelineAvgUs=%.1f framePipelineMaxUs=%lld",
            (long long)(windowUs / 1000),
            (long long)profile.sendCalls, (long long)profile.sendOk, (long long)profile.sendEagain, (long long)profile.sendErrors,
            profile.sendCalls > 0 ? (double)profile.sendTotalUs / profile.sendCalls : -1.0,
            (long long)profile.recvCalls, (long long)profile.recvFrames, (long long)profile.recvEagain,
            (long long)profile.recvEof, (long long)profile.recvErrors,
            profile.recvCalls > 0 ? (double)profile.recvTotalUs / profile.recvCalls : -1.0,
            profile.recvFrames > 0 ? (double)profile.recvSuccessTotalUs / profile.recvFrames : -1.0,
            (long long)profile.hwFrames, (long long)profile.hwFailures,
            profile.hwFrames > 0 ? (double)profile.hwTotalUs / profile.hwFrames : -1.0, (long long)profile.hwMaxUs,
            (long long)profile.swsFrames,
            profile.swsFrames > 0 ? (double)profile.swsTotalUs / profile.swsFrames : -1.0, (long long)profile.swsMaxUs,
            (long long)profile.prepareFrames,
            profile.prepareFrames > 0 ? (double)profile.prepareTotalUs / profile.prepareFrames : -1.0, (long long)profile.prepareMaxUs,
            (long long)profile.frameWaitCalls, (long long)profile.frameWaitBlocked,
            profile.frameWaitCalls > 0 ? (double)profile.frameWaitTotalUs / profile.frameWaitCalls : -1.0, (long long)profile.frameWaitMaxUs,
            profile.framePushCalls > 0 ? (double)profile.framePushTotalUs / profile.framePushCalls : -1.0, (long long)profile.framePushMaxUs,
            (long long)profile.pktPopCalls,
            profile.pktPopCalls > 0 ? (double)profile.pktPopTotalUs / profile.pktPopCalls : -1.0, (long long)profile.pktPopMaxUs,
            (long long)profile.framePipelineFrames,
            profile.framePipelineFrames > 0 ? (double)profile.framePipelineTotalUs / profile.framePipelineFrames : -1.0,
            (long long)profile.framePipelineMaxUs);
        profile.reset(nowUs);
    };

    auto diagTputReset = [&](SessionId sid, SeekGeneration gen) {
        diagTputSid = sid; diagTputGen = gen; diagTputHasData = false;
        diagTputDecodedFrames = 0; diagTputPushedFrames = 0;
        diagTputInvalidPtsFrames = 0; diagTputNonMonotonicPtsFrames = 0;
        diagTputFirstPtsUs = AV_NOPTS_VALUE; diagTputLastPtsUs = AV_NOPTS_VALUE;
        diagTputDecodeStartWallUs = 0;
        diagTputWaitQueueReadyCount = 0; diagTputWaitQueueSeekCount = 0; diagTputWaitQueueAbortCount = 0;
        diagTputWaitQueueTotalUs = 0; diagTputWaitQueueMaxUs = 0;
    };

    auto diagTputEmit = [&](const char* trigger) {
        if (!diagTputHasData) return;
        int64_t wallUs = diagSteadyNowUs() - diagTputDecodeStartWallUs;
        double decodeFps = wallUs > 0 ? diagTputDecodedFrames * 1'000'000.0 / wallUs : -1.0;
        double pushFps = wallUs > 0 ? diagTputPushedFrames * 1'000'000.0 / wallUs : -1.0;
        int64_t mediaUs = (diagTputFirstPtsUs != AV_NOPTS_VALUE && diagTputLastPtsUs != AV_NOPTS_VALUE
                           && diagTputLastPtsUs > diagTputFirstPtsUs)
            ? diagTputLastPtsUs - diagTputFirstPtsUs : -1;
        double mediaRate = (mediaUs > 0 && wallUs > 0) ? (double)mediaUs / wallUs : -1.0;
        Logger::info(LogCategory::Video,
            "VIDEO_DECODE_THROUGHPUT trigger=%s sid=%llu gen=%llu decoded=%lld pushed=%lld validPts=%lld invalidPts=%lld nonMonotonic=%lld firstPtsUs=%lld lastPtsUs=%lld mediaDurationUs=%lld wallDurationUs=%lld decodeFps=%.2f pushFps=%.2f mediaRate=%.3f waitQueueReady=%lld waitQueueSeek=%lld waitQueueAbort=%lld waitQueueTotalMs=%lld waitQueueMaxUs=%lld",
            trigger, (unsigned long long)diagTputSid, (unsigned long long)diagTputGen,
            (long long)diagTputDecodedFrames, (long long)diagTputPushedFrames,
            (long long)(diagTputPushedFrames - diagTputInvalidPtsFrames - diagTputNonMonotonicPtsFrames),
            (long long)diagTputInvalidPtsFrames, (long long)diagTputNonMonotonicPtsFrames,
            (long long)diagTputFirstPtsUs, (long long)diagTputLastPtsUs,
            (long long)mediaUs, (long long)wallUs,
            decodeFps, pushFps, mediaRate,
            (long long)diagTputWaitQueueReadyCount, (long long)diagTputWaitQueueSeekCount,
            (long long)diagTputWaitQueueAbortCount,
            (long long)(diagTputWaitQueueTotalUs / 1000), (long long)diagTputWaitQueueMaxUs);
        diagTputHasData = false;
    };

    auto prerollEmitGateOpen = [&](int64_t acceptedPtsUs) {
        auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        Logger::info(LogCategory::Video,
            "VIDEO_SEEK_GATE_SUMMARY sid=%llu gen=%llu targetUs=%lld "
            "firstDecoded=%lld lastDropped=%lld firstAccepted=%lld deltaToTarget=%lld "
            "dropped=%d invalid=%d readyEventUs=%lld",
            (unsigned long long)prerollSessionId, (unsigned long long)prerollObservedGen, (long long)prerollTargetUs,
            (long long)prerollFirstDecodedPtsUs, (long long)prerollLastDroppedPtsUs, (long long)acceptedPtsUs,
            (long long)(prerollTargetUs > 0 ? acceptedPtsUs - prerollTargetUs : 0),
            prerollDroppedFrames, prerollInvalidPtsFrames, (long long)nowUs);
        int64_t prerollWallUs = prerollDecodeStartWallUs > 0
            ? diagSteadyNowUs() - prerollDecodeStartWallUs : -1;
        Logger::info(LogCategory::Video,
            "VIDEO_SEEK_STAGE_TIMING gen=%llu targetUs=%lld wallUs=%lld "
            "totalDropped=%d earlyDropped=%d postTransferDropped=%d "
            "hwTransferFrames=%d hwTransferFailed=%d hwTransferTotalUs=%lld swscaleTotalUs=%lld "
            "acceptedHwTransferUs=%lld acceptedSwscaleUs=%lld",
            (unsigned long long)prerollObservedGen, (long long)prerollTargetUs,
            (long long)prerollWallUs,
            prerollDroppedFrames, prerollEarlyDroppedFrames, prerollPostTransferDroppedFrames,
            prerollHwTransferFrames, prerollHwTransferFailedFrames,
            (long long)prerollHwTransferTotalUs, (long long)prerollSwscaleTotalUs,
            (long long)prerollAcceptedHwTransferUs, (long long)prerollAcceptedSwscaleUs);
        m_core->reportVideoPrerollReady(prerollSessionId, prerollObservedGen, acceptedPtsUs);
    };

    auto prerollEmitGateAbort = [&](const char* reason) {
        Logger::info(LogCategory::Video,
            "VIDEO_SEEK_PREROLL_GATE_ABORT sid=%llu observedGen=%llu targetUs=%lld dropped=%d reason=%s",
            (unsigned long long)prerollSessionId, (unsigned long long)prerollObservedGen, (long long)prerollTargetUs, prerollDroppedFrames, reason);
    };

    enum class DecodeExitReason : uint8_t {
        None, StopRequested, SessionInactive, CodecChanged,
        PacketQueueAborted, FrameQueueAborted, DecoderError, UnexpectedLoopExit
    };
    DecodeExitReason exitReason{DecodeExitReason::None};

    static std::atomic<uint64_t> nextCallId{0};
    const uint64_t callId = nextCallId.fetch_add(1, std::memory_order_relaxed) + 1;

    const char* lastControlPoint = "loop_enter";
    int diagReceiveEagainCount = 0;
    int diagOuterIterationCount = 0;

    Logger::info(LogCategory::Video,
        "VIDEO_DECODE_CALL_ENTER callId=%llu build=%s %s\n",
        (unsigned long long)callId, __DATE__, __TIME__);

    Logger::info(LogCategory::Video,
        "VIDEO_DECODE_LOOP_ENTER sessionActive=%d abort=%d codec=%p\n",
        m_core->isSessionActive() ? 1 : 0,
        m_playbackAbortRequested ? 1 : 0,
        static_cast<void*>(myVCtx));

    uint64_t outerLoopCount = 0;
    uint64_t currentSid = 0;
    uint64_t currentGen = 0;
    uint64_t packetEpoch = 0;
    bool     identityChanged = false;
    uint64_t packetSid = 0;
    int      sendRetForDiag = 0;
    PacketItem item;
    for (;;) {
        ++outerLoopCount;
        lastControlPoint = "outer_loop_top";
        if (outerLoopCount <= 5) {
            Logger::info(LogCategory::Video,
                "VIDEO_OUTER_LOOP_TOP count=%llu sessionActive=%d abort=%d codecSame=%d\n",
                (unsigned long long)outerLoopCount,
                m_core->isSessionActive() ? 1 : 0,
                m_playbackAbortRequested ? 1 : 0,
                m_videoCodecCtx == myVCtx ? 1 : 0);
        }

        if (!m_core->isSessionActive()) { exitReason = DecodeExitReason::SessionInactive; goto exitLoop; }
        if (m_videoCodecCtx != myVCtx)    { exitReason = DecodeExitReason::CodecChanged;    goto exitLoop; }
        if (m_playbackAbortRequested)     { if (exitReason == DecodeExitReason::None) exitReason = DecodeExitReason::StopRequested; goto exitLoop; }
        if (m_core->isPaused()) { Sleep(10); continue; }
        if (m_core->seekTransitionActive()) { Sleep(10); continue; }

        // QUEUE_STALL: frame waitUntilBelow
        {
            uint64_t curGen = m_core->currentSeekGeneration();
            if (curGen != diagStallGen) { diagStallGen = curGen; diagStallWindowEndUs = diagSteadyNowUs() + 2'000'000; diagFrameWaitStalls = 0; diagPktPopStalls = 0; }
            bool inRecovery = (diagStallWindowEndUs > 0) && (diagSteadyNowUs() < diagStallWindowEndUs) && !m_core->seekTransitionActive();
            if (m_core->videoFrameQueue().size() >= 5) {
                auto t0 = std::chrono::steady_clock::now();
                auto wr = m_core->videoFrameQueue().waitUntilBelow(5);
                auto t1 = std::chrono::steady_clock::now();
                int64_t elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
                int64_t elapsed = elapsedUs / 1000;
                diagTputWaitQueueTotalUs += elapsedUs;
                if (elapsedUs > diagTputWaitQueueMaxUs) diagTputWaitQueueMaxUs = elapsedUs;
                const bool frameWaitSteady = !prerollActive && !m_core->seekTransitionActive();
                if (frameWaitSteady) {
                    profile.frameWaitCalls++;
                    profile.frameWaitTotalUs += elapsedUs;
                    if (elapsedUs > profile.frameWaitMaxUs) profile.frameWaitMaxUs = elapsedUs;
                    if (elapsedUs >= 1000) profile.frameWaitBlocked++;
                }
                switch (wr) {
                case QueueWaitResult::Ready:          diagTputWaitQueueReadyCount++; break;
                case QueueWaitResult::SeekRequested: diagTputWaitQueueSeekCount++; break;
                case QueueWaitResult::Aborted:       diagTputWaitQueueAbortCount++; break;
                }
                if (elapsed > 50 && inRecovery && diagFrameWaitStalls++ < 3) Logger::warn(LogCategory::Video,
                    "QUEUE_STALL queue=videoFrame op=waitUntilBelow dur=%lld gen=%llu", (long long)elapsed, (unsigned long long)curGen);
                if (wr == QueueWaitResult::Aborted) { exitReason = DecodeExitReason::FrameQueueAborted; m_playbackAbortRequested = true; break; }
                if (wr == QueueWaitResult::SeekRequested) continue;
            }
        }
        if (m_playbackAbortRequested) { if (exitReason == DecodeExitReason::None) exitReason = DecodeExitReason::StopRequested; break; }

        // QUEUE_STALL: packet pop
        {
            auto t0 = std::chrono::steady_clock::now();
            auto popResult = m_core->videoPacketQueue().pop(item);
            auto t1 = std::chrono::steady_clock::now();
            int64_t elapsed = diagDurationMs(t0, t1);
            int64_t popElapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
            const bool popSteady = (popResult == QueuePopResult::Data && !prerollActive);
            if (popSteady) {
                profile.pktPopCalls++;
                profile.pktPopTotalUs += popElapsedUs;
                if (popElapsedUs > profile.pktPopMaxUs) profile.pktPopMaxUs = popElapsedUs;
            }
            uint64_t curGen = m_core->currentSeekGeneration();
            bool inRecovery = (diagStallWindowEndUs > 0) && (diagSteadyNowUs() < diagStallWindowEndUs) && !m_core->seekTransitionActive();
            if (elapsed > 50 && inRecovery && diagPktPopStalls++ < 3) Logger::warn(LogCategory::Video,
                "QUEUE_STALL queue=videoPacket op=pop dur=%lld gen=%llu", (long long)elapsed, (unsigned long long)curGen);
            switch (popResult) {
            case QueuePopResult::Data: break;
            case QueuePopResult::Aborted: exitReason = DecodeExitReason::PacketQueueAborted; goto exitLoop;
            case QueuePopResult::SeekRequested: continue;
            case QueuePopResult::ControlChanged: continue;
            case QueuePopResult::EndOfStream: continue;  // no data, loop back
            }
        }

        if (m_videoCodecCtx != myVCtx) break;

        // Flush marker — drain decoder before any validation
        if (item.kind == PacketItemKind::Flush) {
            std::lock_guard<std::mutex> lock(m_videoDecodeMutex);
            avcodec_send_packet(myVCtx, nullptr);
            while (avcodec_receive_frame(myVCtx, frame) == 0) {
                AVFrame* clone = av_frame_clone(frame);
                if (clone) m_core->videoFrameQueue().push(
                    VideoFrameItem::makeData(item.sessionId, item.generation, clone));
                av_frame_unref(frame);
            }
            if (decoderEpochValid) {
                m_core->videoFrameQueue().push(VideoFrameItem::makeFlush(decoderEpochSid, decoderEpochGen));
            } else {
                Logger::warn(LogCategory::Video, "VIDEO_FRAME_FLUSH_SKIPPED reason=invalid_decoder_epoch\n");
            }
            qCDebug(lcVod) << "💧 [V-Decode] 排水完成，冲水帧入队";
            continue;
        }

        // Validate: discard stale packets from old sessions/generations
        currentSid = m_core->currentSession();
        currentGen = m_core->currentSeekGeneration();
        if (item.sessionId != currentSid || item.generation != currentGen) {
            // Per-generation summary: log only first occurrence, count silently after
            static uint64_t staleGen = 0;
            static int staleCount = 0;
            if (item.generation != staleGen) {
                if (staleCount > 0) Logger::info(LogCategory::Video,
                    "VIDEO_PACKET_STALE_DROP_SUMMARY gen=%llu count=%d",
                    (unsigned long long)staleGen, staleCount);
                staleGen = item.generation;
                staleCount = 0;
            }
            if (++staleCount == 1) Logger::info(LogCategory::Video,
                "VIDEO_PACKET_STALE_DROP itemGen=%llu curGen=%llu",
                (unsigned long long)item.generation, (unsigned long long)currentGen);
            continue;  // PacketItem destructor frees packet
        }
        packetEpoch = item.generation;  // from the item itself

        // ── Decoder Epoch: identity boundary detection ──
        identityChanged =
            !lastPacketIdentityValid ||
            item.sessionId != lastPacketSid ||
            item.generation != lastPacketGen;
        if (identityChanged) {
            decoderEpochValid = false;
            decoderEpochSid = 0;
            decoderEpochGen = 0;
            lastPacketSid = item.sessionId;
            lastPacketGen = item.generation;
            lastPacketIdentityValid = true;
        }
        // Establish or verify Epoch
        if (!decoderEpochValid) {
            decoderEpochSid = item.sessionId;
            decoderEpochGen = item.generation;
            decoderEpochValid = true;
        } else if (item.sessionId != decoderEpochSid ||
                   item.generation != decoderEpochGen) {
            Logger::warn(LogCategory::Video,
                "DECODER_EPOCH_VIOLATION epochSid=%llu itemSid=%llu epochGen=%llu itemGen=%llu",
                (unsigned long long)decoderEpochSid, (unsigned long long)item.sessionId,
                (unsigned long long)decoderEpochGen, (unsigned long long)item.generation);
            continue;
        }

        // ── Pre-roll Gate: session + generation transition ──
        packetSid = item.sessionId;
        if (packetEpoch != prerollObservedGen || packetSid != prerollSessionId) {
            // Emit throughput summary for previous generation
            if (diagTputHasData && (packetEpoch != diagTputGen || packetSid != diagTputSid)) {
                diagTputEmit("generation_changed");
                profile.reset(diagSteadyNowUs());
            }
            if (prerollActive) prerollEmitGateAbort(
                packetSid != prerollSessionId ? "session_changed" : "generation_changed");
            prerollSessionId = packetSid;
            prerollObservedGen = packetEpoch;
            prerollDroppedFrames = 0;
            prerollInvalidPtsFrames = 0;
            prerollFirstDecodedPtsUs = AV_NOPTS_VALUE;
            prerollLastDroppedPtsUs = AV_NOPTS_VALUE;
            // Stage timing
            prerollDecodeStartWallUs = 0;
            prerollEarlyDroppedFrames = 0;
            prerollPostTransferDroppedFrames = 0;
            prerollHwTransferFrames = 0;
            prerollHwTransferFailedFrames = 0;
            prerollHwTransferTotalUs = 0;
            prerollSwscaleTotalUs = 0;
            prerollAcceptedHwTransferUs = 0;
            prerollAcceptedSwscaleUs = 0;
            int64_t targetUs = 0;
            if (packetEpoch == 0) {
                prerollActive = false;
            } else if (m_core->seekTargetFor(packetSid, packetEpoch, targetUs)) {
                prerollTargetUs = targetUs;
                prerollActive = true;
            } else {
                prerollActive = false;
                Logger::warn(LogCategory::Video,
                    "VIDEO_SEEK_PREROLL_GATE_ABORT observedGen=%llu reason=target_not_found",
                    (unsigned long long)packetEpoch);
            }
        }

        sendRetForDiag = 0;
        {
            std::lock_guard<std::mutex> lock(m_videoDecodeMutex);
            auto sendT0 = std::chrono::steady_clock::now();
            int sendRet = avcodec_send_packet(myVCtx, item.packet);
            sendRetForDiag = sendRet;
            int64_t sendUs = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - sendT0).count();
            const bool sendSteady = (item.kind == PacketItemKind::Data &&
                item.generation == decoderEpochGen && !prerollActive);
            if (sendSteady) {
                profile.sendCalls++;
                profile.sendTotalUs += sendUs;
                if (sendRet == 0) profile.sendOk++;
                else if (sendRet == AVERROR(EAGAIN)) profile.sendEagain++;
                else profile.sendErrors++;
            }
            lastControlPoint = "before_receive_frame";
            if (sendRet == 0) {
                while (true) {
                    auto recvT0 = std::chrono::steady_clock::now();
                    int recvRet = avcodec_receive_frame(myVCtx, frame);
                    int64_t recvUs = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - recvT0).count();
                    // ── Re-check steady state (preroll may have ended mid-loop) ──
                    const bool recvSteady = (item.kind == PacketItemKind::Data &&
                        item.generation == decoderEpochGen && !prerollActive);
                    if (recvRet != 0) {
                        if (recvRet == AVERROR(EAGAIN) && ++diagReceiveEagainCount <= 3) {
                            Logger::info(LogCategory::Video,
                                "VIDEO_RECEIVE_EAGAIN count=%d\n", diagReceiveEagainCount);
                        }
                        if (recvSteady) {
                            profile.recvCalls++;
                            profile.recvTotalUs += recvUs;
                            if (recvRet == AVERROR(EAGAIN)) profile.recvEagain++;
                            else if (recvRet == AVERROR_EOF) profile.recvEof++;
                            else profile.recvErrors++;
                        }
                        lastControlPoint = "after_receive_loop";
                        break;  // exit receive loop
                    }
                    // ── Success: start per-frame pipeline clock ──
                    const int64_t framePipelineT0 = diagSteadyNowUs();
                    if (recvSteady) {
                        profile.recvCalls++;
                        profile.recvTotalUs += recvUs;
                        profile.recvFrames++;
                        profile.recvSuccessTotalUs += recvUs;
                    }
                    // Identity switch BEFORE any counting
                    if (!diagTputHasData ||
                        decoderEpochSid != diagTputSid ||
                        decoderEpochGen != diagTputGen) {
                        if (diagTputHasData) diagTputEmit("generation_changed");
                        profile.reset(diagSteadyNowUs());
                        diagTputReset(decoderEpochSid, decoderEpochGen);
                        diagTputHasData = true;
                        diagTputDecodeStartWallUs = diagSteadyNowUs();
                    }
                    diagTputDecodedFrames++;

                    // ── P1: Early PTS check — avoid expensive HW transfer for pre-target frames ──
                    // Uses evaluatePrerollEarlyDrop() which performs a single-lock snapshot of
                    // seekTransitionActive + sid/gen + Gate state + targetUs + PTS comparison,
                    // closing the TOCTOU window between check and drop.
                    if (prerollActive) {
                        const int64_t earlyPtsUs = prerollFramePtsUs(frame);
                        if (prerollFirstDecodedPtsUs == AV_NOPTS_VALUE) {
                            prerollFirstDecodedPtsUs = earlyPtsUs;
                            prerollDecodeStartWallUs = diagSteadyNowUs();
                        }
                        const auto decision = m_core->evaluatePrerollEarlyDrop(
                            prerollSessionId, prerollObservedGen, earlyPtsUs);
                        if (decision == PlayerCore::PrerollEarlyDropDecision::Drop) {
                            ++prerollEarlyDroppedFrames;
                            ++prerollDroppedFrames;
                            prerollLastDroppedPtsUs = earlyPtsUs;
                            av_frame_unref(frame);
                            continue;
                        }
                    }

                    // ── ZC-3: First-frame diagnostic + probe ──
                    ZeroCopyState zcState = m_zeroCopyState.load(std::memory_order_acquire);
                    static bool firstFrameDiagLogged = false;
                    if (!firstFrameDiagLogged) {
                        firstFrameDiagLogged = true;
                        const char* fmtName = av_get_pix_fmt_name(static_cast<AVPixelFormat>(frame->format));
                        Logger::info(LogCategory::Video,
                            "D3D11_FIRST_FRAME_DIAG zcState=%d frameFormat=%d(%s) expectedD3D11=%d "
                            "data0=%p data1=%llu hw_frames_ctx=%p\n",
                            static_cast<int>(zcState), frame->format,
                            fmtName ? fmtName : "null",
                            static_cast<int>(AV_PIX_FMT_D3D11),
                            static_cast<void*>(frame->data[0]),
                            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(frame->data[1])),
                            static_cast<void*>(frame->hw_frames_ctx));
                    }

                    bool probedThisFrame = false;
                    if (zcState == ZeroCopyState::Probing &&
                        frame->format == AV_PIX_FMT_D3D11) {
                        bool probeOk = false;
                        const char* probeResult = "no_d3d11_renderer";

                        D3D11VideoFrameView probeView;
                        probeView.frame  = frame;
                        probeView.texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
                        probeView.arraySlice = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(frame->data[1]));
                        probeView.width  = frame->width;
                        probeView.height = frame->height;

                        auto* d3d11 = dynamic_cast<D3D11Renderer*>(m_renderItem);
                        if (d3d11) {
                            if (d3d11->probeNativeFrame(probeView)) {
                                probeOk = true;
                                D3D11_TEXTURE2D_DESC desc{};
                                probeView.texture->GetDesc(&desc);
                                probeResult = (desc.Format == DXGI_FORMAT_P010) ? "P010" : "NV12";
                            } else {
                                probeResult = "renderer_probe_failed";
                            }
                        }

                        zcState = probeOk ? ZeroCopyState::Enabled : ZeroCopyState::Failed;
                        m_zeroCopyState.store(zcState, std::memory_order_release);
                        probedThisFrame = true;
                        diagProbeFrameConsumed++;
                        Logger::info(LogCategory::Video,
                            "D3D11_ZERO_COPY_PROBE_RESULT result=%s\n", probeResult);
                        Logger::info(LogCategory::Video,
                            "D3D11_ZERO_COPY_SESSION_STATE new=%s\n",
                            probeOk ? "enabled" : "failed");
                    }

                    // ── Seek Gate + stale check (before native/CPU split — works for both paths) ──
                    const int64_t gatePtsUs = prerollFramePtsUs(frame);
                    if (prerollFirstDecodedPtsUs == AV_NOPTS_VALUE) {
                        prerollFirstDecodedPtsUs = gatePtsUs;
                        prerollDecodeStartWallUs = diagSteadyNowUs();
                    }
                    if (prerollActive) {
                        if (gatePtsUs == AV_NOPTS_VALUE) {
                            ++prerollInvalidPtsFrames;
                            av_frame_unref(frame); continue;
                        }
                        if (gatePtsUs < prerollTargetUs) {
                            ++prerollDroppedFrames;
                            prerollLastDroppedPtsUs = gatePtsUs;
                            av_frame_unref(frame); continue;
                        }
                        prerollActive = false;
                        prerollEmitGateOpen(gatePtsUs);
                    }
                    if (m_core->seekTransitionActive() || packetEpoch != m_core->currentSeekGeneration()) {
                        av_frame_unref(frame); continue;
                    }

                    // ── Native/CPU split (frame is still D3D11 here) ──
                    if (!probedThisFrame && zcState == ZeroCopyState::Enabled &&
                        frame->format == AV_PIX_FMT_D3D11) {
                        AVFrame* nativeClone = av_frame_clone(frame);
                        if (nativeClone) {
                            m_core->videoFrameQueue().push(
                                VideoFrameItem::makeData(decoderEpochSid, decoderEpochGen,
                                    nativeClone, VideoFrameStorage::D3D11Native));
                            diagTputPushedFrames++;
                            diagNativeFrames++;
                            if (recvSteady) {
                                const int64_t pipelineUs = diagSteadyNowUs() - framePipelineT0;
                                profile.framePipelineFrames++;
                                profile.framePipelineTotalUs += pipelineUs;
                                if (pipelineUs > profile.framePipelineMaxUs) profile.framePipelineMaxUs = pipelineUs;
                                profile.steadyFramesSinceDump++;
                                const int64_t nowUs = diagSteadyNowUs();
                                if (nowUs - profile.lastDumpUs >= kDecodeProfileDumpIntervalUs ||
                                    profile.steadyFramesSinceDump >= kDecodeProfileDumpFrameCount) {
                                    profileEmit(nowUs);
                                }
                            }
                            av_frame_unref(frame);
                            continue;
                        }
                        // clone failed — fall through to CPU path
                    }

                    // CUDA→CPU（保存时间戳）
                    int64_t frameHwTransferUs = 0;
                bool frameHwTransferSucceeded = false;
                if (frame->format == AV_PIX_FMT_CUDA || frame->format == AV_PIX_FMT_D3D11) {
                        int64_t pts = frame->pts, dts = frame->pkt_dts, dur = frame->duration;
                        int64_t bestPts = frame->best_effort_timestamp;
                        AVFrame* sw = av_frame_alloc();
                        auto hwT0 = std::chrono::steady_clock::now();
                        int transferRet = av_hwframe_transfer_data(sw, frame, 0);
                        frameHwTransferUs = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - hwT0).count();
                        prerollHwTransferTotalUs += frameHwTransferUs;
                        if (recvSteady) {
                            profile.hwFrames++;
                            profile.hwTotalUs += frameHwTransferUs;
                            if (frameHwTransferUs > profile.hwMaxUs) profile.hwMaxUs = frameHwTransferUs;
                        }
                        if (transferRet >= 0) {
                            frameHwTransferSucceeded = true;
                            ++prerollHwTransferFrames;
                            av_frame_unref(frame);
                            av_frame_move_ref(frame, sw);
                            frame->pts = pts; frame->pkt_dts = dts; frame->duration = dur;
                            frame->best_effort_timestamp = bestPts;
                        } else {
                            ++prerollHwTransferFailedFrames;
                            if (recvSteady) profile.hwFailures++;
                        }
                        av_frame_free(&sw);
                        if (frame->format == AV_PIX_FMT_D3D11 || frame->format == AV_PIX_FMT_CUDA)
                        { av_frame_unref(frame); continue; }
                    }

                    // 非 YUV420P → 转换
                    int64_t frameSwscaleUs = 0;
                    bool frameSwscaleExecuted = false;
                    if (frame->format != AV_PIX_FMT_YUV420P) {
                        if (!toYuv420Ctx || toYuv420W != frame->width) {
                            toYuv420W = frame->width;
                            toYuv420Ctx = sws_getContext(frame->width, frame->height, (AVPixelFormat)frame->format,
                                frame->width, frame->height, AV_PIX_FMT_YUV420P, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
                        }
                        if (toYuv420Ctx) {
                            AVFrame* yuv = av_frame_alloc();
                            yuv->width = frame->width; yuv->height = frame->height;
                            yuv->format = AV_PIX_FMT_YUV420P;
                            av_frame_get_buffer(yuv, 0);
                            auto swsT0 = std::chrono::steady_clock::now();
                            sws_scale(toYuv420Ctx, frame->data, frame->linesize, 0, frame->height, yuv->data, yuv->linesize);
                            frameSwscaleUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - swsT0).count();
                            frameSwscaleExecuted = true;
                            prerollSwscaleTotalUs += frameSwscaleUs;
                            if (recvSteady) {
                                profile.swsFrames++;
                                profile.swsTotalUs += frameSwscaleUs;
                                if (frameSwscaleUs > profile.swsMaxUs) profile.swsMaxUs = frameSwscaleUs;
                            }
                            yuv->pts = frame->pts; yuv->pkt_dts = frame->pkt_dts; yuv->duration = frame->duration;
                            yuv->best_effort_timestamp = frame->best_effort_timestamp;
                            av_frame_unref(frame);
                            av_frame_move_ref(frame, yuv);
                            av_frame_free(&yuv);
                        }
                    }

                    // ── CPU path (Gate already executed before native/CPU split) ──
                    {
                    diagCpuFallbackFrames++;
                    AVFrame* clone = av_frame_clone(frame);
                    if (clone) {
                        auto pushT0 = std::chrono::steady_clock::now();
                        const int64_t pushPtsUs = prerollFramePtsUs(frame);
                        m_core->videoFrameQueue().push(
                            VideoFrameItem::makeData(decoderEpochSid, decoderEpochGen, clone));
                        int64_t pushUs = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - pushT0).count();
                        if (recvSteady) {
                            profile.prepareFrames++;
                            profile.prepareTotalUs += pushUs;
                            if (pushUs > profile.prepareMaxUs) profile.prepareMaxUs = pushUs;
                            // Frame pipeline: receive success → push complete
                            const int64_t pipelineUs = diagSteadyNowUs() - framePipelineT0;
                            profile.framePipelineFrames++;
                            profile.framePipelineTotalUs += pipelineUs;
                            if (pipelineUs > profile.framePipelineMaxUs) profile.framePipelineMaxUs = pipelineUs;
                            // Dump trigger
                            profile.steadyFramesSinceDump++;
                            const int64_t nowUs = diagSteadyNowUs();
                            if (nowUs - profile.lastDumpUs >= kDecodeProfileDumpIntervalUs ||
                                profile.steadyFramesSinceDump >= kDecodeProfileDumpFrameCount) {
                                profileEmit(nowUs);
                            }
                        }
                        diagTputPushedFrames++;
                        if (pushPtsUs == AV_NOPTS_VALUE) {
                            diagTputInvalidPtsFrames++;
                        } else {
                            if (diagTputFirstPtsUs == AV_NOPTS_VALUE) diagTputFirstPtsUs = pushPtsUs;
                            if (diagTputLastPtsUs != AV_NOPTS_VALUE && pushPtsUs < diagTputLastPtsUs)
                                diagTputNonMonotonicPtsFrames++;
                            diagTputLastPtsUs = pushPtsUs;
                        }
                    }
                    av_frame_unref(frame);
                }
            }
        }
        lastControlPoint = "outer_iteration_end";
        if (++diagOuterIterationCount <= 5) {
            Logger::info(LogCategory::Video,
                "VIDEO_OUTER_ITER_END count=%d sendRet=%d\n",
                diagOuterIterationCount, sendRetForDiag);
        }
        continue;  // explicit: return to for(;;) top
    } // for(;;)
exitLoop:
    // Decode thread is done — always wake render thread
    if (exitReason == DecodeExitReason::None)
        exitReason = DecodeExitReason::UnexpectedLoopExit;
    m_core->videoFrameQueue().abort();

    Logger::info(LogCategory::Video,
        "VIDEO_DECODE_THREAD_EXIT reason=%d lastControl=%s "
        "sessionActive=%d abort=%d codecSame=%d currentCodec=%p expectedCodec=%p\n",
        (int)exitReason,
        lastControlPoint,
        m_core->isSessionActive() ? 1 : 0,
        m_playbackAbortRequested ? 1 : 0,
        m_videoCodecCtx == myVCtx ? 1 : 0,
        static_cast<void*>(m_videoCodecCtx),
        static_cast<void*>(myVCtx));

    // Emit final throughput summary
    diagTputEmit("thread_exit");
    // Flush pending stale-drop summary
    { static uint64_t staleGen = 0; static int staleCount = 0;
      if (staleCount > 0) { Logger::info(LogCategory::Video, "VIDEO_PACKET_STALE_DROP_SUMMARY gen=%llu count=%d (exit)", (unsigned long long)staleGen, staleCount); staleCount = 0; } }
    if (prerollActive) prerollEmitGateAbort("thread_exit");

    // ── ZC-3 benchmark summary ──
    {
        int64_t hwTotal = prerollHwTransferTotalUs;
        int64_t hwCount = prerollHwTransferFrames;
        int64_t swsTotal = prerollSwscaleTotalUs;
        Logger::info(LogCategory::Video,
            "ZERO_COPY_BENCHMARK_SUMMARY "
            "nativeFrames=%lld cpuFallback=%lld probeFrame=%lld "
            "hwTransferFrames=%lld hwTransferAvgUs=%.1f hwTransferTotalUs=%lld "
            "swsFrames=%lld swsTotalUs=%lld swsAvgUs=%.1f "
            "decodedTotal=%lld",
            (long long)diagNativeFrames, (long long)diagCpuFallbackFrames, (long long)diagProbeFrameConsumed,
            (long long)hwCount, hwCount > 0 ? (double)hwTotal / hwCount : -1.0, (long long)hwTotal,
            (long long)prerollHwTransferFrames, (long long)swsTotal,
            prerollHwTransferFrames > 0 ? (double)swsTotal / prerollHwTransferFrames : -1.0,
            (long long)(diagNativeFrames + diagCpuFallbackFrames + diagProbeFrameConsumed));
    }

    Logger::info(LogCategory::Video, "VIDEO_DECODE_CLEANUP_BEGIN\n");
    av_frame_free(&frame);
    Logger::info(LogCategory::Video, "VIDEO_DECODE_CLEANUP_AVFRAME_FREED\n");
    if (toYuv420Ctx) { sws_freeContext(toYuv420Ctx); toYuv420Ctx = nullptr; }
    Logger::info(LogCategory::Video, "VIDEO_DECODE_CLEANUP_DONE callId=%llu\n",
        (unsigned long long)callId);

    qCDebug(lcVod) << "⏹️ [V-Decode线程] 安全退出！";
    return;
} // runVideoDecode
}
