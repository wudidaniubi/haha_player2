#pragma once

#include "TrackBuffer.h"
#include <cstdint>

// ── M2: Read-only buffer diagnostics. No queue/strategy modification. ──

struct TrackBufferLimits {
    int audioMaxBytes{0};
    int videoMaxBytes{0};
    int softFullPermille{900};  // 900‰ = 90%
};

enum class BufferDiagFlag : std::uint32_t {
    None           = 0,
    AudioSoftFull  = 1 << 0,
    VideoSoftFull  = 1 << 1,
    AudioHeavySkew = 1 << 2,
    VideoHeavySkew = 1 << 3
};

inline BufferDiagFlag operator|(BufferDiagFlag a, BufferDiagFlag b) {
    return static_cast<BufferDiagFlag>(static_cast<std::uint32_t>(a) | static_cast<std::uint32_t>(b));
}

inline bool hasFlag(std::uint32_t flags, BufferDiagFlag f) {
    return (flags & static_cast<std::uint32_t>(f)) != 0;
}

struct BufferDiagnosis {
    int audioFillPermille{0};
    int videoFillPermille{0};
    std::uint32_t flags{0};
};

class BufferController {
public:
    // Pure analysis — no side effects, no queue access.
    static BufferDiagnosis analyze(
            const TrackBufferStats& audio,
            const TrackBufferStats& video,
            bool hasAudio,
            bool hasVideo,
            const TrackBufferLimits& limits) {

        BufferDiagnosis d;

        if (hasAudio && limits.audioMaxBytes > 0) {
            d.audioFillPermille = (int)(audio.currentBytes * 1000LL / limits.audioMaxBytes);
            if (d.audioFillPermille >= limits.softFullPermille)
                d.flags |= static_cast<std::uint32_t>(BufferDiagFlag::AudioSoftFull);
        }

        if (hasVideo && limits.videoMaxBytes > 0) {
            d.videoFillPermille = (int)(video.currentBytes * 1000LL / limits.videoMaxBytes);
            if (d.videoFillPermille >= limits.softFullPermille)
                d.flags |= static_cast<std::uint32_t>(BufferDiagFlag::VideoSoftFull);
        }

        // Skew: one track near limit while the other is relatively empty
        if (hasAudio && hasVideo) {
            const bool audioNearLimit = d.audioFillPermille >= limits.softFullPermille;
            const bool videoNearLimit = d.videoFillPermille >= limits.softFullPermille;
            constexpr int kLowFillPermille = 250;

            if (videoNearLimit && hasAudio && d.audioFillPermille <= kLowFillPermille)
                d.flags |= static_cast<std::uint32_t>(BufferDiagFlag::VideoHeavySkew);
            if (audioNearLimit && hasVideo && d.videoFillPermille <= kLowFillPermille)
                d.flags |= static_cast<std::uint32_t>(BufferDiagFlag::AudioHeavySkew);
        }

        return d;
    }
};
