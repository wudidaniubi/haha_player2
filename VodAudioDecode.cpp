#include "VodController.h"
#include "PlayerCore.h"
#include "Logger.h"
#include <cmath>
#include <QDebug>

Q_LOGGING_CATEGORY(lcADec, "media.adec")
#define lcVod lcADec

void VodController::runAudioDecode()
{
    qCDebug(lcVod) << "▶️ [A-Decode线程] 已启动";

    AVCodecContext* myACtx = m_audioCodecCtx;
    SwrContext* mySwrCtx = m_swrCtx;
    if (!myACtx || !mySwrCtx) return;

    AVFrame* frame = av_frame_alloc();

    // Capture output format for peak calculation
    int outChannels = 2;
    bool outIsPlanar = false;
    double audioTimeBase = m_audioTimeBase;
    AVRational audioStreamTb = m_borrowedFormatCtx
        ? m_borrowedFormatCtx->streams[m_audioStreamIdx]->time_base
        : AVRational{1, 44100};

    auto framePtsToUs = [&](AVFrame* f) -> int64_t {
        if (!f || f->pts == AV_NOPTS_VALUE) return AV_NOPTS_VALUE;
        return av_rescale_q(f->pts, audioStreamTb, AVRational{1, AV_TIME_BASE});
    };

    // ── Diagnostics: per-generation tracking ──
    uint64_t diagAudioGen = 0;
    int64_t  diagAudioTargetUs = 0;
    bool     diagFirstPcmForGen = false;
    int      diagClipDiscardedFrames = 0;
    int64_t  diagClipDiscardedBytes = 0;
    int64_t  diagFirstAcceptedPcmPtsUs = 0;
    double   diagClipTargetSeconds = 0;
    // QUEUE_STALL
    uint64_t diagStallGen = 0;
    int64_t  diagStallWindowEndUs = 0;
    int      diagPktPopStalls = 0, diagPcmBpStalls = 0;

    // ── Audio Hold Buffer (2B-2B-2B: skeleton, enforcement not active) ──
    // ── Output format (runtime, from Swr resampler config) ──
    const int audioBytesPerSample = av_get_bytes_per_sample(m_outSampleFmt);
    const int audioChannels = m_outChannelLayout.nb_channels;
    const int audioBytesPerFrame = audioChannels * audioBytesPerSample;
    const bool audioFormatPacked = !av_sample_fmt_is_planar(m_outSampleFmt);

    // ── PCM startup window (runtime format) ──
    static constexpr int64_t kHoldStartupTargetUs = 400'000;
    size_t holdStartupMaxBytes = 0;
    {
        const int64_t startupFrames = av_rescale_rnd(
            kHoldStartupTargetUs, (int64_t)m_outSampleRate, AV_TIME_BASE, AV_ROUND_UP);
        holdStartupMaxBytes = (size_t)startupFrames * (size_t)audioBytesPerFrame;
    }
    Logger::info(LogCategory::Audio,
        "AUDIO_PREROLL_PCM_WINDOW_CONFIG targetUs=%lld targetBytes=%zu sampleRate=%d bpf=%d\n",
        (long long)kHoldStartupTargetUs, holdStartupMaxBytes, m_outSampleRate, audioBytesPerFrame);

    // ── Buffer capacity (env-overridable, default 8MB for success path) ──
    static constexpr size_t kDefaultAudioPrerollMaxBytes = 8 * 1024 * 1024;
    static size_t audioPrerollMaxBytes = [](){
        const char* v = std::getenv("PLAYER_TEST_AUDIO_PREROLL_MAX_BYTES");
        size_t val = kDefaultAudioPrerollMaxBytes;
        const char* source = "default";
        if (v) { long n = std::atol(v); if (n > 0) { val = (size_t)n; source = "environment"; } }
        Logger::info(LogCategory::Audio, "AUDIO_PREROLL_BUFFER_CONFIG maxBytes=%zu source=%s\n", val, source);
        return val;
    }();

    std::deque<AudioPcmItem> audioHoldBuffer;
    SessionId      audioHoldSid{0};
    SeekGeneration  audioHoldGen{0};
    uint64_t        audioHoldSeq{0};
    bool            audioHoldIdentityValid{false};
    size_t          audioHoldBufferedBytes{0};
    int64_t         audioHoldFirstPtsUs{AV_NOPTS_VALUE};
    int64_t         audioHoldLastEndPtsUs{AV_NOPTS_VALUE};

    // ── P0-1B-1B-2: Decode batch control ───────────────────────────
    enum class RouteAudioResult : uint8_t { Continue, WindowFullReached };
    bool decoderOutputDrainPending = false;
    bool drainBeginLogged = false;
    bool drainIdentityValid = false;
    SessionId drainSid = 0;
    SeekGeneration drainGen = 0;
    uint64_t drainSeq = 0;
    int64_t drainDecodedFrames = 0;
    int64_t drainSubmittedItems = 0;
    int64_t drainSubmittedBytes = 0;
    int64_t drainConvertErrors = 0;

    // ── P0-1B-1A: AudioReady deferral + virtual window tracking ──
    int64_t firstAudiblePtsUs = AV_NOPTS_VALUE;
    bool     firstAudibleSaved = false;
    SessionId     firstAudibleSid = 0;
    SeekGeneration firstAudibleGen = 0;
    uint64_t       firstAudibleSeq = 0;
    bool virtualWindowLogged = false;

    // ── P0-1B-0: Deferred compressed packet backlog ─────────────────
    enum class DeferredMode : uint8_t { Inactive, Accumulating, Aligning, Draining };
    DeferredMode deferredMode{DeferredMode::Inactive};
    std::deque<PacketItem> deferredAudioPackets;
    size_t deferredPacketsBytes{0};
    int64_t deferredFirstPtsUs{AV_NOPTS_VALUE};
    int64_t deferredLastPtsUs{AV_NOPTS_VALUE};
    static constexpr size_t kMaxDeferredBytes = 512 * 1024;
    static constexpr int64_t kMaxDeferredMediaUs = 30'000'000;

    // ── P0-1B-0: Pending codec input (EAGAIN-safe) ─────────────────
    std::optional<PacketItem> pendingInput;

    // AudioReady dedup (thread-local, not static)
    SessionId      lastAudioReadySid{0};
    SeekGeneration lastAudioReadyGen{0};
    bool           hasReportedAudioReady{false};

    // ── Unified local hold state reset (call on ALL terminal paths) ──
    auto resetAudioHoldLocalState = [&]() {
        audioHoldBuffer.clear();
        audioHoldBufferedBytes = 0;
        audioHoldFirstPtsUs = AV_NOPTS_VALUE;
        audioHoldLastEndPtsUs = AV_NOPTS_VALUE;
        audioHoldIdentityValid = false;
        audioHoldSid = 0;
        audioHoldGen = 0;
        audioHoldSeq = 0;

        firstAudibleSaved = false;
        firstAudiblePtsUs = AV_NOPTS_VALUE;
        firstAudibleSid = 0;
        firstAudibleGen = 0;
        firstAudibleSeq = 0;

        virtualWindowLogged = false;
        drainBeginLogged = false;
        // Note: decoderOutputDrainPending NOT cleared here.
        // It survives normal Release so the drain path runs after markReleased.
        // It is cleared on terminal resets (Seek/Stop/Cancel/Fail) via clearAllAudioHoldState,
        // and when the drain actually completes (EAGAIN).
    };

    auto clearHoldBuffer = [&](const char* reason) {
        const size_t n = audioHoldBuffer.size();
        if (n == 0) { audioHoldIdentityValid = false; audioHoldSid = 0; audioHoldGen = 0; audioHoldSeq = 0; return; }
        Logger::info(LogCategory::Audio,
            "AUDIO_PREROLL_BUFFER_CLEAR sid=%llu gen=%llu reason=%s items=%zu bytes=%zu",
            (unsigned long long)audioHoldSid, (unsigned long long)audioHoldGen, reason,
            n, (size_t)audioHoldBufferedBytes);
        audioHoldBuffer.clear();
        audioHoldBufferedBytes = 0;
        audioHoldFirstPtsUs = AV_NOPTS_VALUE;
        audioHoldLastEndPtsUs = AV_NOPTS_VALUE;
        audioHoldIdentityValid = false;
        audioHoldSid = 0; audioHoldGen = 0; audioHoldSeq = 0;
    };

    auto emitHoldBufferSummary = [&](const char* trigger) {
        const size_t n = audioHoldBuffer.size();
        if (n == 0) return;
        int64_t durationUs = (audioHoldFirstPtsUs != AV_NOPTS_VALUE &&
                              audioHoldLastEndPtsUs != AV_NOPTS_VALUE &&
                              audioHoldLastEndPtsUs > audioHoldFirstPtsUs)
            ? audioHoldLastEndPtsUs - audioHoldFirstPtsUs : -1;
        Logger::info(LogCategory::Audio,
            "AUDIO_PREROLL_BUFFER_SUMMARY sid=%llu gen=%llu seq=%llu items=%zu bytes=%zu firstPtsUs=%lld lastEndPtsUs=%lld durationUs=%lld trigger=%s",
            (unsigned long long)audioHoldSid, (unsigned long long)audioHoldGen,
            (unsigned long long)audioHoldSeq, n, (size_t)audioHoldBufferedBytes,
            (long long)audioHoldFirstPtsUs, (long long)audioHoldLastEndPtsUs,
            (long long)durationUs, trigger);
    };

    // ── P0-1B-0: Unified state cleanup ──────────────────────────────
    auto clearAllAudioHoldState = [&](const char* reason) {
        if (!audioHoldBuffer.empty()) {
            emitHoldBufferSummary(reason);
            clearHoldBuffer(reason);
        }
        if (!deferredAudioPackets.empty()) {
            Logger::info(LogCategory::Audio,
                "AUDIO_PREROLL_DEFER_CLEAR sid=%llu gen=%llu packets=%zu bytes=%zu reason=%s",
                (unsigned long long)audioHoldSid, (unsigned long long)audioHoldGen,
                deferredAudioPackets.size(), deferredPacketsBytes, reason);
            deferredAudioPackets.clear();
            deferredPacketsBytes = 0;
            deferredFirstPtsUs = AV_NOPTS_VALUE;
            deferredLastPtsUs = AV_NOPTS_VALUE;
        }
        pendingInput.reset();
        decoderOutputDrainPending = false;
        drainBeginLogged = false;
        drainIdentityValid = false;
        drainSid = 0; drainGen = 0; drainSeq = 0;
        deferredMode = DeferredMode::Inactive;
        resetAudioHoldLocalState();
    };

    // ── Hold buffer release (2D-3B: clip + transfer + markReleased) ──
    auto tryReleaseAudioHoldBuffer = [&]() -> bool {
        const auto snap = m_core->audioPrerollSnapshot();

        // Validate prerequisites
        if (snap.state != AudioPrerollState::Releasing) return false;
        if (!snap.releaseRequested) return false;
        if (snap.sid != audioHoldSid || snap.gen != audioHoldGen) return false;
        if (snap.commonStartUs == AV_NOPTS_VALUE) return false;
        if (!audioFormatPacked || audioBytesPerFrame <= 0 || m_outSampleRate <= 0) {
            m_core->failAudioPreroll(audioHoldSid, audioHoldGen, AudioPrerollTerminalReason::InternalError);
            emitHoldBufferSummary("invalid_format");
            clearHoldBuffer("invalid_format");
            return false;
        }

        const int64_t commonStartUs = snap.commonStartUs;
        const SessionId releaseSid = audioHoldSid;
        const SeekGeneration releaseGen = audioHoldGen;
        const uint64_t releaseSeq = audioHoldSeq;
        bool submittedAny = false;
        int64_t discardedItems = 0, discardedBytes = 0, clippedFrames = 0, submittedItems = 0, submittedBytesTotal = 0;
        int64_t firstSubmittedPtsUs = AV_NOPTS_VALUE;

        Logger::info(LogCategory::Audio,
            "AUDIO_PREROLL_RELEASE_BEGIN sid=%llu gen=%llu seq=%llu commonStartUs=%lld bufferItems=%zu",
            (unsigned long long)releaseSid, (unsigned long long)releaseGen,
            (unsigned long long)releaseSeq, (long long)commonStartUs, audioHoldBuffer.size());

        while (!audioHoldBuffer.empty()) {
            // Per-item lifecycle check
            if (m_playbackAbortRequested) break;
            {
                const auto reSnap = m_core->audioPrerollSnapshot();
                if (reSnap.state != AudioPrerollState::Releasing || !reSnap.releaseRequested) break;
                if (reSnap.sid != releaseSid || reSnap.gen != releaseGen) break;
            }

            auto& item = audioHoldBuffer.front();

            // Integrity checks
            if (item.readOffset > item.size) {
                m_core->failAudioPreroll(releaseSid, releaseGen, AudioPrerollTerminalReason::InternalError);
                emitHoldBufferSummary("invalid_read_offset");
                clearHoldBuffer("invalid_read_offset");
                return false;
            }
            const size_t remainingBytes = item.size - item.readOffset;
            if (remainingBytes == 0) {
                audioHoldBuffer.pop_front();
                continue;
            }
            if (remainingBytes % (size_t)audioBytesPerFrame != 0) {
                m_core->failAudioPreroll(releaseSid, releaseGen, AudioPrerollTerminalReason::InternalError);
                emitHoldBufferSummary("misaligned_frame");
                clearHoldBuffer("misaligned_frame");
                return false;
            }
            if (item.speedPercent <= 0) {
                m_core->failAudioPreroll(releaseSid, releaseGen, AudioPrerollTerminalReason::InternalError);
                emitHoldBufferSummary("invalid_speed");
                clearHoldBuffer("invalid_speed");
                return false;
            }

            // Compute item end PTS (single av_rescale_rnd, round up)
            const int64_t outputFrames = (int64_t)remainingBytes / audioBytesPerFrame;
            const int64_t mediaDurationUs = av_rescale_rnd(
                outputFrames,
                (int64_t)AV_TIME_BASE * item.speedPercent,
                (int64_t)m_outSampleRate * 100,
                AV_ROUND_UP);
            const int64_t itemEndUs = item.ptsUs + mediaDurationUs;

            // Entire item before commonStart → discard
            if (itemEndUs <= commonStartUs) {
                const size_t sz = remainingBytes;
                audioHoldBufferedBytes -= sz;
                discardedItems++; discardedBytes += (int64_t)sz;
                audioHoldBuffer.pop_front();
                continue;
            }

            // Straddling item → clip
            if (item.ptsUs < commonStartUs) {
                const int64_t deltaUs = commonStartUs - item.ptsUs;
                const int64_t framesToDrop = av_rescale_rnd(
                    deltaUs,
                    (int64_t)m_outSampleRate * 100,
                    (int64_t)AV_TIME_BASE * item.speedPercent,
                    AV_ROUND_UP);
                const int64_t clampedFrames = std::min(framesToDrop, outputFrames);
                const size_t dropBytes = (size_t)clampedFrames * (size_t)audioBytesPerFrame;

                item.readOffset += dropBytes;
                audioHoldBufferedBytes -= dropBytes;
                clippedFrames += clampedFrames;

                const int64_t ptsAdvanceUs = av_rescale_rnd(
                    clampedFrames,
                    (int64_t)AV_TIME_BASE * item.speedPercent,
                    (int64_t)m_outSampleRate * 100,
                    AV_ROUND_UP);
                item.ptsUs += ptsAdvanceUs;

                Logger::info(LogCategory::Audio,
                    "AUDIO_PREROLL_RELEASE_CLIP sid=%llu gen=%llu origPtsUs=%lld droppedFrames=%lld newPtsUs=%lld commonStartUs=%lld",
                    (unsigned long long)releaseSid, (unsigned long long)releaseGen,
                    (long long)(item.ptsUs - ptsAdvanceUs), (long long)clampedFrames,
                    (long long)item.ptsUs, (long long)commonStartUs);

                // Clip consumed entire item
                if (item.readOffset >= item.size) {
                    audioHoldBuffer.pop_front();
                    continue;
                }
            }

            // Submit valid item
            const size_t bytesToSubmit = item.size - item.readOffset;
            audioHoldBufferedBytes -= bytesToSubmit;
            if (firstSubmittedPtsUs == AV_NOPTS_VALUE) firstSubmittedPtsUs = item.ptsUs;
            submittedItems++; submittedBytesTotal += (int64_t)bytesToSubmit;

            AudioPcmItem output = std::move(item);
            audioHoldBuffer.pop_front();
            m_core->submitDecodedAudio(std::move(output));
            submittedAny = true;
        }

        // Summary
        Logger::info(LogCategory::Audio,
            "AUDIO_PREROLL_RELEASE_SUMMARY sid=%llu gen=%llu discardedItems=%lld discardedBytes=%lld clippedFrames=%lld submittedItems=%lld submittedBytes=%lld firstSubmittedPtsUs=%lld commonStartUs=%lld",
            (unsigned long long)releaseSid, (unsigned long long)releaseGen,
            (long long)discardedItems, (long long)discardedBytes, (long long)clippedFrames,
            (long long)submittedItems, (long long)submittedBytesTotal,
            (long long)firstSubmittedPtsUs, (long long)commonStartUs);

        // Mark released only if buffer fully drained and at least one valid PCM submitted
        if (audioHoldBuffer.empty() && submittedAny) {
            const bool marked = m_core->markAudioPrerollReleased(releaseSid, releaseGen, releaseSeq);
            if (marked) {
                // State-machine authoritative log in PlayerCore::markAudioPrerollReleased
                resetAudioHoldLocalState();
                return true;
            }
        }

        return false;
    };

    // ── Audio Decoder Epoch: output identity ──
    SessionId      audioEpochSid{0};
    SeekGeneration audioEpochGen{0};
    bool           audioEpochValid{false};
    SessionId      lastAudioPacketSid{0};
    SeekGeneration lastAudioPacketGen{0};
    bool           lastAudioPacketIdentityValid{false};

    auto diagEmitAudioSummary = [&]() {
        if (diagAudioGen > 0) Logger::info(LogCategory::Audio,
            "AUDIO_SEEK_CLIP_SUMMARY observedGen=%llu targetUs=%lld clipTarget=%.3f discardedFrames=%d discardedBytes=%lld firstAcceptedPtsUs=%lld",
            (unsigned long long)diagAudioGen, (long long)diagAudioTargetUs, diagClipTargetSeconds,
            diagClipDiscardedFrames, (long long)diagClipDiscardedBytes, (long long)diagFirstAcceptedPcmPtsUs);
    };

    // ── Unified decoded audio routing ────────────────────────────
    auto routeDecodedAudio = [&](SessionId epochSid, SeekGeneration epochGen, AudioPcmItem&& item) -> RouteAudioResult {
        // 1. Item identity must match decoder epoch
        if (item.sessionId != epochSid || item.generation != epochGen) return RouteAudioResult::Continue;

        // 2. Read control snapshot first (needed for Ready deferral decision)
        const auto snap = m_core->audioPrerollSnapshot();

        // 3. Report AudioReady once per (sid, gen)
        //    When enforcement is active and Holding: defer until WindowFull
        const bool enforceActive = snap.enforcementEnabled &&
            (snap.state == AudioPrerollState::Holding ||
             snap.state == AudioPrerollState::WindowFull ||
             snap.state == AudioPrerollState::Releasing);
        const bool shouldReportReady =
            item.generation > 0 &&
            item.ptsUs != AV_NOPTS_VALUE &&
            (!hasReportedAudioReady ||
             item.sessionId != lastAudioReadySid ||
             item.generation != lastAudioReadyGen);
        if (shouldReportReady && !enforceActive) {
            m_core->reportAudioPrerollReady(item.sessionId, item.generation, item.ptsUs);
            lastAudioReadySid = item.sessionId;
            lastAudioReadyGen = item.generation;
            hasReportedAudioReady = true;
        }
        // For enforcement mode: save first audible PTS, report after WindowFull
        if (shouldReportReady && enforceActive && !firstAudibleSaved) {
            firstAudiblePtsUs = item.ptsUs;
            firstAudibleSid = item.sessionId;
            firstAudibleGen = item.generation;
            firstAudibleSeq = snap.seq;
            firstAudibleSaved = true;
        }

        // 4. Enforcement disabled in 2B → always passthrough
        if (!snap.enforcementEnabled) {
            m_core->submitDecodedAudio(std::move(item));
            return RouteAudioResult::Continue;
        }

        // ── Below: enforcement-enabled path (not active in 2B) ──

        // 5. Identity must match core context
        if (snap.sid != item.sessionId || snap.gen != item.generation) return RouteAudioResult::Continue;

        // 6. Explicit state dispatch
        switch (snap.state) {
        case AudioPrerollState::Holding:
            break; // proceed to buffer

        case AudioPrerollState::Releasing:
            // Always buffer first, then try release if requested
            break; // proceed to buffer — release attempted after push

        case AudioPrerollState::Released:
        case AudioPrerollState::Inactive:
            m_core->submitDecodedAudio(std::move(item));
            return RouteAudioResult::Continue;

        case AudioPrerollState::Cancelled:
        case AudioPrerollState::Failed:
            return RouteAudioResult::Continue; // transaction terminated, discard
        }

        // 7. Buffer identity: bind or verify
        if (!audioHoldIdentityValid) {
            // First binding of new transaction — reset any residual local state
            if (!audioHoldBuffer.empty()) {
                emitHoldBufferSummary("stale_residual");
            }
            resetAudioHoldLocalState();
            audioHoldSid = item.sessionId;
            audioHoldGen = item.generation;
            audioHoldSeq = snap.seq;
            audioHoldIdentityValid = true;
        } else if (item.sessionId != audioHoldSid || item.generation != audioHoldGen) {
            // Identity mismatch with existing buffer → close old, discard current
            emitHoldBufferSummary("identity_mismatch");
            clearHoldBuffer("identity_mismatch");
            return RouteAudioResult::Continue;
        }

        // 8. Validate item integrity
        if (item.readOffset > item.size) {
            m_core->failAudioPreroll(audioHoldSid, audioHoldGen,
                AudioPrerollTerminalReason::InternalError);
            emitHoldBufferSummary("invalid_read_offset");
            clearHoldBuffer("invalid_read_offset");
            return RouteAudioResult::Continue;
        }
        if (m_outSampleRate <= 0 || item.speedPercent <= 0) {
            m_core->failAudioPreroll(audioHoldSid, audioHoldGen,
                AudioPrerollTerminalReason::InternalError);
            emitHoldBufferSummary("invalid_format_params");
            clearHoldBuffer("invalid_format_params");
            return RouteAudioResult::Continue;
        }

        // 9. Capacity check (underflow-safe)
        const size_t remainingBytes = item.size - item.readOffset;
        if (remainingBytes % audioBytesPerFrame != 0) {
            m_core->failAudioPreroll(audioHoldSid, audioHoldGen,
                AudioPrerollTerminalReason::InternalError);
            emitHoldBufferSummary("misaligned_frame");
            clearHoldBuffer("misaligned_frame");
            return RouteAudioResult::Continue;
        }
        const bool byteOverflow =
            audioHoldBufferedBytes > audioPrerollMaxBytes ||
            remainingBytes > audioPrerollMaxBytes - audioHoldBufferedBytes;
        if (byteOverflow) {
            m_core->failAudioPreroll(audioHoldSid, audioHoldGen,
                AudioPrerollTerminalReason::Overflow);
            emitHoldBufferSummary("overflow");
            clearHoldBuffer("overflow");
            return RouteAudioResult::Continue;
        }

        // 10. Push to hold buffer
        audioHoldBufferedBytes += remainingBytes;
        if (item.ptsUs != AV_NOPTS_VALUE) {
            if (audioHoldFirstPtsUs == AV_NOPTS_VALUE)
                audioHoldFirstPtsUs = item.ptsUs;
            const int64_t outputFrames = static_cast<int64_t>(remainingBytes) / audioBytesPerFrame;
            const int64_t outputDurationUs = outputFrames * 1'000'000LL / m_outSampleRate;
            const int64_t mediaDurationUs = outputDurationUs * static_cast<int64_t>(item.speedPercent) / 100;
            const int64_t itemEndPtsUs = item.ptsUs + mediaDurationUs;
            if (audioHoldLastEndPtsUs != AV_NOPTS_VALUE && itemEndPtsUs < audioHoldLastEndPtsUs) {
                // Non-monotonic PTS — fail the transaction
                m_core->failAudioPreroll(audioHoldSid, audioHoldGen,
                    AudioPrerollTerminalReason::InternalError);
                emitHoldBufferSummary("pts_non_monotonic");
                clearHoldBuffer("pts_non_monotonic");
                return RouteAudioResult::Continue;
            }
            audioHoldLastEndPtsUs = itemEndPtsUs;
        }
        // ── P0-1B-R0: Virtual window diagnostic (once per hold identity) ──
        if (!virtualWindowLogged && audioHoldBufferedBytes >= holdStartupMaxBytes) {
            virtualWindowLogged = true;
            auto trackStats = m_core->audioTrackBuffer().statistics();
            m_core->diagSetVirtualWindowSnapshot(trackStats.pushBytes, trackStats.currentBytes);
            Logger::info(LogCategory::Audio,
                "AUDIO_PREROLL_VIRTUAL_WINDOW_REACHED sid=%llu gen=%llu seq=%llu "
                "pcmBufferedBytes=%zu holdStartupBytes=%zu "
                "windowPushBytes=%llu windowCurrentBytes=%d windowPktCount=%d wallUs=%lld",
                (unsigned long long)audioHoldSid, (unsigned long long)audioHoldGen,
                (unsigned long long)audioHoldSeq,
                audioHoldBufferedBytes, holdStartupMaxBytes,
                (unsigned long long)trackStats.pushBytes, trackStats.currentBytes,
                trackStats.packetCount, (long long)diagSteadyNowUs());
        }

        // ── P0-1B-1A: WindowFull transition (validate identity BEFORE marking) ──
        bool windowFullTransitioned = false;
        if (snap.enforcementEnabled &&
            audioHoldBufferedBytes >= holdStartupMaxBytes &&
            snap.state == AudioPrerollState::Holding &&
            audioHoldIdentityValid &&
            snap.sid == audioHoldSid && snap.gen == audioHoldGen && snap.seq == audioHoldSeq) {

            const bool firstAudibleValid =
                firstAudibleSaved &&
                firstAudiblePtsUs != AV_NOPTS_VALUE &&
                firstAudibleSid == audioHoldSid &&
                firstAudibleGen == audioHoldGen &&
                firstAudibleSeq == audioHoldSeq;

            if (!firstAudibleValid) {
                Logger::error(LogCategory::Audio,
                    "AUDIO_PREROLL_READY_IDENTITY_ERROR holdSid=%llu holdGen=%llu holdSeq=%llu "
                    "firstSid=%llu firstGen=%llu firstSeq=%llu firstPts=%lld",
                    (unsigned long long)audioHoldSid, (unsigned long long)audioHoldGen, (unsigned long long)audioHoldSeq,
                    (unsigned long long)firstAudibleSid, (unsigned long long)firstAudibleGen, (unsigned long long)firstAudibleSeq,
                    (long long)firstAudiblePtsUs);
            } else if (m_core->markAudioPrerollWindowFull(audioHoldSid, audioHoldGen, audioHoldSeq)) {
                windowFullTransitioned = true;
                m_core->reportAudioPrerollReady(audioHoldSid, audioHoldGen, firstAudiblePtsUs);
                lastAudioReadySid = audioHoldSid;
                lastAudioReadyGen = audioHoldGen;
                hasReportedAudioReady = true;
            }
        }

        const bool justReachedWindowFull = windowFullTransitioned;
        audioHoldBuffer.push_back(std::move(item));
        // Signal WindowFullReached to break the decode batch
        if (justReachedWindowFull) {
            decoderOutputDrainPending = true;
            drainIdentityValid = true;
            drainSid = audioHoldSid;
            drainGen = audioHoldGen;
            drainSeq = audioHoldSeq;
            Logger::info(LogCategory::Audio,
                "AUDIO_PREROLL_DECODE_BATCH_STOPPED sid=%llu gen=%llu seq=%llu bufferedBytes=%zu",
                (unsigned long long)audioHoldSid, (unsigned long long)audioHoldGen,
                (unsigned long long)audioHoldSeq, audioHoldBufferedBytes);
            return RouteAudioResult::WindowFullReached;
        }
        // If Releasing + releaseRequested, try to drain buffer now
        if (snap.state == AudioPrerollState::Releasing && snap.releaseRequested) {
            tryReleaseAudioHoldBuffer();
        }
        return RouteAudioResult::Continue;
    };

    auto drainSoundTouch = [&](SessionId epochSid, SeekGeneration epochGen, int64_t ptsUs) -> bool {
        soundtouch::SAMPLETYPE temp[4096 * 2];
        int received;
        while ((received = m_soundTouch->receiveSamples(temp, 4096)) > 0) {
            int dataSize = received * 2 * (int)sizeof(int16_t);
            auto buf = std::make_unique<uint8_t[]>(dataSize);
            memcpy(buf.get(), temp, dataSize);
            auto item = AudioPcmItem::makePcm(epochSid, epochGen, ptsUs, m_speedPercent.load(std::memory_order_relaxed), std::move(buf), dataSize);
            auto rr = routeDecodedAudio(epochSid, epochGen, std::move(item));
            if (rr == RouteAudioResult::WindowFullReached) return true;
        }
        return false;
    };

    auto processPCM = [&](SessionId epochSid, SeekGeneration epochGen, uint8_t* buf, int samples, int64_t ptsUs) -> bool {
        bool useST = (m_speedPercent.load(std::memory_order_relaxed) != 100);
        if (useST) {
            std::lock_guard<std::mutex> stLock(m_soundTouchMutex);
            m_soundTouch->putSamples((const soundtouch::SAMPLETYPE*)buf, samples);
            if (drainSoundTouch(epochSid, epochGen, ptsUs)) { delete[] buf; return true; }
            delete[] buf;
        } else {
            int sampleCount = samples * 2;
            m_audioManager->applyGain((int16_t*)buf, sampleCount);
            auto pcmBuf = std::unique_ptr<uint8_t[]>(buf);
            int pcmSize = samples * 2 * 2;
            auto item = AudioPcmItem::makePcm(epochSid, epochGen, ptsUs, m_speedPercent.load(std::memory_order_relaxed), std::move(pcmBuf), pcmSize);
            auto rr = routeDecodedAudio(epochSid, epochGen, std::move(item));
            if (rr == RouteAudioResult::WindowFullReached) {
                Logger::info(LogCategory::Audio,
                    "AUDIO_PREROLL_BATCH_RESULT result=WindowFullReached gen=%llu",
                    (unsigned long long)epochGen);
                return true;
            }
            if (m_audioClipping) {
                m_audioClipping = false;
            }
        }
		return false;
	};

    while (m_core->isSessionActive() && m_audioCodecCtx == myACtx) {
        if (m_playbackAbortRequested) break;
        if (m_core->isPaused()) { Sleep(10); continue; }

        // ── P0-1B-1B-3: Releasing → try release before any blocking ──
        if (audioHoldIdentityValid) {
            const auto preSnap = m_core->audioPrerollSnapshot();
            if (preSnap.state == AudioPrerollState::Releasing && preSnap.releaseRequested) {
                tryReleaseAudioHoldBuffer();
            }
        }

        // ── P0-1B-1B-3: WindowFull → real control wait ──
        if (audioHoldIdentityValid) {
            const auto ctrlSnap = m_core->audioPrerollSnapshot();
            if (ctrlSnap.enforcementEnabled &&
                ctrlSnap.state == AudioPrerollState::WindowFull &&
                ctrlSnap.sid == audioHoldSid &&
                ctrlSnap.gen == audioHoldGen &&
                ctrlSnap.seq == audioHoldSeq) {

                Logger::info(LogCategory::Audio,
                    "AUDIO_PREROLL_CONTROL_WAIT_ENTER sid=%llu gen=%llu seq=%llu",
                    (unsigned long long)audioHoldSid, (unsigned long long)audioHoldGen,
                    (unsigned long long)audioHoldSeq);

                auto wr = m_core->audioTrackBuffer().waitControlOrInterrupt();

                const char* resultName = "Unknown";
                switch (wr) {
                case AVPacketQueue::ControlWaitResult::ControlChanged: resultName = "ControlChanged"; break;
                case AVPacketQueue::ControlWaitResult::SeekRequested:  resultName = "SeekRequested"; break;
                case AVPacketQueue::ControlWaitResult::Aborted:        resultName = "Aborted"; break;
                }
                Logger::info(LogCategory::Audio,
                    "AUDIO_PREROLL_CONTROL_WAIT_EXIT sid=%llu gen=%llu result=%s",
                    (unsigned long long)audioHoldSid, (unsigned long long)audioHoldGen, resultName);

                if (wr == AVPacketQueue::ControlWaitResult::Aborted) goto exitLoop;

                if (wr == AVPacketQueue::ControlWaitResult::SeekRequested) {
                    // Clear old generation hold + drain state so loop top does not re-enter wait
                    if (!audioHoldBuffer.empty()) {
                        emitHoldBufferSummary("seek_interrupted");
                    }
                    resetAudioHoldLocalState();
                    decoderOutputDrainPending = false;
                    drainBeginLogged = false;
                    drainIdentityValid = false;
                    drainSid = 0; drainGen = 0; drainSeq = 0;
                    continue;
                }
                // ControlChanged → loop top handles Releasing+releaseRequested
                continue;
            }
        }

        // ── P0-1B-1B-3: drain Codec/SoundTouch residuals after Release ──
        if (decoderOutputDrainPending) {
            if (!drainBeginLogged) {
                drainBeginLogged = true;
                drainDecodedFrames = 0; drainSubmittedItems = 0;
                drainSubmittedBytes = 0; drainConvertErrors = 0;
                Logger::info(LogCategory::Audio,
                    "AUDIO_DECODER_RESIDUAL_DRAIN_BEGIN sid=%llu gen=%llu seq=%llu",
                    (unsigned long long)drainSid, (unsigned long long)drainGen,
                    (unsigned long long)drainSeq);
            }
            int recvRet;
            {
                std::lock_guard<std::mutex> lock(m_audioDecodeMutex);
                recvRet = avcodec_receive_frame(myACtx, frame);
            }
            if (recvRet == AVERROR(EAGAIN) || recvRet == AVERROR_EOF) {
                // Codec fully drained
                decoderOutputDrainPending = false;
                const char* reason = (recvRet == AVERROR_EOF) ? "eof" : "eagain";
                Logger::info(LogCategory::Audio,
                    "AUDIO_DECODER_RESIDUAL_DRAIN_END sid=%llu gen=%llu seq=%llu "
                    "decodedFrames=%lld submittedItems=%lld submittedBytes=%lld "
                    "convertErrors=%lld reason=%s recvRet=%d",
                    (unsigned long long)drainSid, (unsigned long long)drainGen,
                    (unsigned long long)drainSeq,
                    (long long)drainDecodedFrames, (long long)drainSubmittedItems,
                    (long long)drainSubmittedBytes, (long long)drainConvertErrors,
                    reason, recvRet);
                drainBeginLogged = false;
                drainIdentityValid = false;
            } else if (recvRet < 0) {
                // Decoder error
                decoderOutputDrainPending = false;
                Logger::error(LogCategory::Audio,
                    "AUDIO_DECODER_RESIDUAL_DRAIN_END sid=%llu gen=%llu seq=%llu "
                    "decodedFrames=%lld submittedItems=%lld submittedBytes=%lld "
                    "convertErrors=%lld reason=error recvRet=%d",
                    (unsigned long long)drainSid, (unsigned long long)drainGen,
                    (unsigned long long)drainSeq,
                    (long long)drainDecodedFrames, (long long)drainSubmittedItems,
                    (long long)drainSubmittedBytes, (long long)drainConvertErrors, recvRet);
                drainBeginLogged = false;
                drainIdentityValid = false;
            } else {
                // Drain residual frame through normal Passthrough (Released state)
                drainDecodedFrames++;
                int out_samples = av_rescale_rnd(swr_get_delay(mySwrCtx, myACtx->sample_rate) + frame->nb_samples, m_outSampleRate, myACtx->sample_rate, AV_ROUND_UP);
                int out_buffer_size = av_samples_get_buffer_size(nullptr, audioChannels, out_samples, m_outSampleFmt, 1);
                if (out_buffer_size <= 0) {
                    drainConvertErrors++;
                    av_frame_unref(frame);
                    continue;
                }
                auto out_buffer = std::make_unique<uint8_t[]>(static_cast<size_t>(out_buffer_size));
                uint8_t* out_data = out_buffer.get();
                int real_out_samples = swr_convert(mySwrCtx, &out_data, out_samples, (const uint8_t**)frame->data, frame->nb_samples);
                if (real_out_samples > 0) {
                    int pcmSize = real_out_samples * audioBytesPerFrame;
                    auto pcmItem = AudioPcmItem::makePcm(audioEpochSid, audioEpochGen,
                        av_rescale_q(frame->pts != AV_NOPTS_VALUE ? frame->pts : 0,
                            m_borrowedFormatCtx ? m_borrowedFormatCtx->streams[m_audioStreamIdx]->time_base : AVRational{1,44100},
                            AVRational{1, AV_TIME_BASE}),
                        m_speedPercent.load(std::memory_order_relaxed), std::move(out_buffer),
                        pcmSize);
                    m_core->submitDecodedAudio(std::move(pcmItem));
                    drainSubmittedItems++;
                    drainSubmittedBytes += pcmSize;
                } else {
                    if (real_out_samples < 0) drainConvertErrors++;
                }
                av_frame_unref(frame);
                continue;
            }
        }

        // QUEUE_STALL: audio packet pop
        PacketItem item;
        {
            auto t0 = std::chrono::steady_clock::now();
            auto popResult = m_core->audioPacketQueue().pop(item);
            int64_t elapsed = diagDurationMs(t0, std::chrono::steady_clock::now());
            uint64_t curGen = m_core->currentSeekGeneration();
            if (curGen != diagStallGen) { diagStallGen = curGen; diagStallWindowEndUs = diagSteadyNowUs() + 2'000'000; diagPktPopStalls = 0; diagPcmBpStalls = 0; }
            bool inRecovery = (diagStallWindowEndUs > 0) && (diagSteadyNowUs() < diagStallWindowEndUs) && !m_core->seekTransitionActive();
            if (elapsed > 50 && inRecovery && diagPktPopStalls++ < 3) Logger::warn(LogCategory::Audio,
                "QUEUE_STALL queue=audioPacket op=pop dur=%lld gen=%llu", (long long)elapsed, (unsigned long long)curGen);
            switch (popResult) {
            case QueuePopResult::Data: break;
            case QueuePopResult::Aborted: goto exitLoop;
            case QueuePopResult::SeekRequested: continue;
            case QueuePopResult::ControlChanged: {
                const auto snap = m_core->audioPrerollSnapshot();
                Logger::info(LogCategory::Audio,
                    "AUDIO_PREROLL_CONTROL_WAKE sid=%llu gen=%llu seq=%llu state=%d releaseRequested=%d commonStartUs=%lld",
                    (unsigned long long)snap.sid, (unsigned long long)snap.gen, (unsigned long long)snap.seq,
                    (int)snap.state, (int)snap.releaseRequested, (long long)snap.commonStartUs);
                tryReleaseAudioHoldBuffer();
                continue;
            }
            case QueuePopResult::EndOfStream: break;  // drained via Flush item
            }
        }

        if (m_audioCodecCtx != myACtx) break;

        // Flush marker — drain decoder before any validation
        bool flush = (item.kind == PacketItemKind::Flush);
        if (flush) {
            if (m_speedPercent.load(std::memory_order_relaxed) != 100) {
                std::lock_guard<std::mutex> stLock(m_soundTouchMutex);
                m_soundTouch->flush();
                if (audioEpochValid) drainSoundTouch(audioEpochSid, audioEpochGen, AV_NOPTS_VALUE);
            }
        }

        // Validate: discard stale packets from old sessions/generations
        if (!flush) {
            const uint64_t currentSid = m_core->currentSession();
            const uint64_t currentGen = m_core->currentSeekGeneration();
            if (item.sessionId != currentSid || item.generation != currentGen) {
                // Per-generation summary
                static uint64_t staleAudioGen = 0;
                static int staleAudioCount = 0;
                if (item.generation != staleAudioGen) {
                    if (staleAudioCount > 0) Logger::info(LogCategory::Audio,
                        "AUDIO_PACKET_STALE_DROP_SUMMARY gen=%llu count=%d",
                        (unsigned long long)staleAudioGen, staleAudioCount);
                    staleAudioGen = item.generation;
                    staleAudioCount = 0;
                }
                if (++staleAudioCount == 1) Logger::info(LogCategory::Audio,
                    "AUDIO_PACKET_STALE_DROP itemGen=%llu curGen=%llu",
                    (unsigned long long)item.generation, (unsigned long long)currentGen);
                continue;
            }

            // ── Audio Decoder Epoch: identity boundary + establish/verify ──
            const bool identityChanged =
                !lastAudioPacketIdentityValid ||
                item.sessionId != lastAudioPacketSid ||
                item.generation != lastAudioPacketGen;
            if (identityChanged) {
                audioEpochValid = false;
                audioEpochSid = 0;
                audioEpochGen = 0;
                lastAudioPacketSid = item.sessionId;
                lastAudioPacketGen = item.generation;
                lastAudioPacketIdentityValid = true;
            }
            if (!audioEpochValid) {
                audioEpochSid = item.sessionId;
                audioEpochGen = item.generation;
                audioEpochValid = true;
            } else if (item.sessionId != audioEpochSid ||
                       item.generation != audioEpochGen) {
                static int epochViolationCount = 0;
                if (++epochViolationCount <= 3) Logger::warn(LogCategory::Audio,
                    "AUDIO_DECODER_EPOCH_VIOLATION epochSid=%llu itemSid=%llu epochGen=%llu itemGen=%llu",
                    (unsigned long long)audioEpochSid, (unsigned long long)item.sessionId,
                    (unsigned long long)audioEpochGen, (unsigned long long)item.generation);
                continue;
            }
        }
        const uint64_t packetEpoch = flush ? m_core->currentSeekGeneration() : item.generation;

        // ── Audio hold buffer: release / close if core identity changed ──
        if (audioHoldIdentityValid) {
            const auto holdSnap = m_core->audioPrerollSnapshot();
            // Try release if Releasing + releaseRequested
            if (holdSnap.state == AudioPrerollState::Releasing && holdSnap.releaseRequested) {
                tryReleaseAudioHoldBuffer();
            }
            // Re-check after release attempt
            const auto holdSnap2 = m_core->audioPrerollSnapshot();
            const bool identityChanged =
                holdSnap2.sid != audioHoldSid || holdSnap2.gen != audioHoldGen;
            const bool terminalState =
                holdSnap2.state == AudioPrerollState::Cancelled ||
                holdSnap2.state == AudioPrerollState::Failed ||
                holdSnap2.state == AudioPrerollState::Released ||
                holdSnap2.state == AudioPrerollState::Inactive;
            if (identityChanged || terminalState) {
                if (!audioHoldBuffer.empty()) {
                    emitHoldBufferSummary(identityChanged ? "identity_changed" : "terminal_state");
                    clearHoldBuffer(identityChanged ? "identity_changed" : "terminal_state");
                } else {
                    audioHoldIdentityValid = false;
                    audioHoldSid = 0; audioHoldGen = 0; audioHoldSeq = 0;
                }
            }
        }

        // ── Diagnostics: generation transition ──
        if (packetEpoch != diagAudioGen) {
            diagEmitAudioSummary();
            diagAudioGen = packetEpoch;
            m_core->seekTargetFor(item.sessionId, packetEpoch, diagAudioTargetUs);
            diagFirstPcmForGen = false;
            diagClipDiscardedFrames = 0;
            diagClipDiscardedBytes = 0;
            diagFirstAcceptedPcmPtsUs = 0;
            diagClipTargetSeconds = m_clipTargetSeconds.load();
        }

        int sendRet;
        {
            std::lock_guard<std::mutex> lock(m_audioDecodeMutex);
            sendRet = avcodec_send_packet(myACtx, flush ? nullptr : item.packet);
        }
        if (sendRet != 0) continue;

        while (true) {
            int recvRet;
            {
                std::lock_guard<std::mutex> lock(m_audioDecodeMutex);
                recvRet = avcodec_receive_frame(myACtx, frame);
            }

            if (recvRet != 0) break;

            int out_samples = av_rescale_rnd(swr_get_delay(mySwrCtx, myACtx->sample_rate) + frame->nb_samples, m_outSampleRate, myACtx->sample_rate, AV_ROUND_UP);
            int out_buffer_size = av_samples_get_buffer_size(nullptr, 2, out_samples, m_outSampleFmt, 1);
            uint8_t* out_buffer = new uint8_t[out_buffer_size];
            int real_out_samples = swr_convert(mySwrCtx, &out_buffer, out_samples, (const uint8_t**)frame->data, frame->nb_samples);

            // Guard: during seek, discard in-flight frames from stale packetEpoch
            if (m_core->seekTransitionActive() || packetEpoch != m_core->currentSeekGeneration()) {
                delete[] out_buffer; av_frame_unref(frame); continue;
            }

            // Audio clipping: drop frames entirely before target, trim straddling frame
            int64_t clipTrimmedSamples = 0;
            if (m_audioClipping) {
                if (frame->pts != AV_NOPTS_VALUE) {
                    double audioPts = frame->pts * m_audioTimeBase;
                    double clipTargetS = m_clipTargetSeconds.load();
                    double frameDurationS = (double)real_out_samples / m_outSampleRate;
                    double frameEndS = audioPts + frameDurationS;
                    if (frameEndS <= clipTargetS) {
                        diagClipDiscardedFrames++;
                        diagClipDiscardedBytes += out_buffer_size;
                        delete[] out_buffer; av_frame_unref(frame); continue;
                    }
                    if (audioPts < clipTargetS && real_out_samples > 0) {
                        const int bytesPerSample = 2, outputChannels = 2;
                        const int bytesPerFrame = bytesPerSample * outputChannels;
                        int64_t trimSamples = (int64_t)std::ceil((clipTargetS - audioPts) * m_outSampleRate);
                        if (trimSamples > 0 && trimSamples < real_out_samples) {
                            int64_t trimBytes = trimSamples * bytesPerFrame;
                            int keptSamples = real_out_samples - (int)trimSamples;
                            int keptBytes = keptSamples * bytesPerFrame;
                            // memmove valid portion to buffer start (processPCM takes ownership via delete[])
                            memmove(out_buffer, out_buffer + trimBytes, keptBytes);
                            real_out_samples = keptSamples;
                            out_buffer_size = keptBytes;
                            clipTrimmedSamples = trimSamples;
                            diagClipDiscardedFrames++;
                            diagClipDiscardedBytes += trimBytes;
                        }
                    }
                }
            }
            // Diag: first accepted PCM frame (after precision clipping)
            int64_t actualPtsUs = framePtsToUs(frame);
            if (clipTrimmedSamples > 0 && actualPtsUs != AV_NOPTS_VALUE) {
                actualPtsUs += (int64_t)clipTrimmedSamples * 1'000'000LL / m_outSampleRate;
            }
            if (!diagFirstPcmForGen && frame->pts != AV_NOPTS_VALUE) {
                diagFirstPcmForGen = true;
                diagFirstAcceptedPcmPtsUs = actualPtsUs;
                Logger::info(LogCategory::Audio,
                    "AUDIO_SEEK_FIRST_DECODED observedGen=%llu targetUs=%lld firstPcmPtsUs=%lld deltaUs=%lld",
                    (unsigned long long)packetEpoch, (long long)diagAudioTargetUs,
                    (long long)diagFirstAcceptedPcmPtsUs,
                    (long long)(diagAudioTargetUs > 0 ? diagFirstAcceptedPcmPtsUs - diagAudioTargetUs : 0));
            }
            if (processPCM(audioEpochSid, audioEpochGen, out_buffer, real_out_samples, actualPtsUs)) {
                av_frame_unref(frame);
                // ── P0-1B-1B-3: Force residual drain test hook ──
                static bool forceResidualDrain = [](){
                    const char* v = std::getenv("PLAYER_TEST_AUDIO_FORCE_RESIDUAL_DRAIN");
                    bool en = (v && v[0] == '1' && v[1] == '\0');
                    Logger::info(LogCategory::Audio,
                        "AUDIO_RESIDUAL_DRAIN_TEST_CONFIG enabled=%d source=%s",
                        (int)en, v ? "environment" : "default");
                    return en;
                }();
                if (forceResidualDrain) {
                    decoderOutputDrainPending = true;
                    drainIdentityValid = true;
                    drainSid = audioHoldSid;
                    drainGen = audioHoldGen;
                    drainSeq = audioHoldSeq;
                    Logger::info(LogCategory::Audio,
                        "AUDIO_RESIDUAL_DRAIN_TEST_ARMED sid=%llu gen=%llu seq=%llu",
                        (unsigned long long)audioHoldSid, (unsigned long long)audioHoldGen,
                        (unsigned long long)audioHoldSeq);
                }
                break;
            }
            av_frame_unref(frame);
        }

        if (flush && m_speedPercent.load(std::memory_order_relaxed) != 100) {
            std::lock_guard<std::mutex> stLock(m_soundTouchMutex);
            m_soundTouch->flush(); if (audioEpochValid) drainSoundTouch(audioEpochSid, audioEpochGen, AV_NOPTS_VALUE); }
        if (flush) qCDebug(lcVod) << "💧 [A-Decode] 排水完成";

        // 音频队列水位 ≤200ms
        const int MAX_AUDIO_BYTES = 44100 * 2 * 2 / 5;
        {
            auto bpStart = std::chrono::steady_clock::now();
            while (m_core->audioPcmQueue().getByteSize() > MAX_AUDIO_BYTES) {
                if (m_playbackAbortRequested ||
                    (m_core && m_core->seekTransitionActive())) {
                    break;
                }
                Sleep(5);
            }
            int64_t bpElapsed = diagDurationMs(bpStart, std::chrono::steady_clock::now());
            bool inRecovery = (diagStallWindowEndUs > 0) && (diagSteadyNowUs() < diagStallWindowEndUs) && !m_core->seekTransitionActive();
            if (bpElapsed > 50 && inRecovery && diagPcmBpStalls++ < 3) Logger::warn(LogCategory::Audio,
                "QUEUE_STALL queue=audioPcm op=backpressure dur=%lld gen=%llu", (long long)bpElapsed, (unsigned long long)diagAudioGen);
        }

        // PacketItem RAII: item destructor frees packet at end of iteration
    }
exitLoop:
    // Flush audio hold buffer
    if (!audioHoldBuffer.empty()) {
        emitHoldBufferSummary("thread_exit");
        clearHoldBuffer("thread_exit");
    }
    { static uint64_t staleAudioGen = 0; static int staleAudioCount = 0;
      if (staleAudioCount > 0) { Logger::info(LogCategory::Audio, "AUDIO_PACKET_STALE_DROP_SUMMARY gen=%llu count=%d (exit)", (unsigned long long)staleAudioGen, staleAudioCount); staleAudioCount = 0; } }
    diagEmitAudioSummary();
    av_frame_free(&frame);
    Logger::info(LogCategory::Audio, "AUDIO_DECODE_THREAD_EXIT\n");
    qCDebug(lcVod) << "⏹️ [A-Decode线程] 安全退出！";
}
