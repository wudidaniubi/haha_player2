#pragma once
#include <cstdint>
#include <string>

struct OpenRequest {
    std::string url;
    int64_t timeoutUs{0};
};

enum class OpenResultStatus { Prepared, Failed, Aborted };

struct OpenResult {
    uint64_t sessionId{0};
    OpenResultStatus status{OpenResultStatus::Failed};
    int ffmpegError{0};
    std::string error;
};
