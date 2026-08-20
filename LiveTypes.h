#pragma once
#include <cstdint>

enum class LiveState { Idle, Starting, Running, Stopping, Stopped, Error };

struct LiveStats {
    int encFps    = 0;
    int newDesk   = 0;
    int reuseDesk = 0;
    int camFps    = 0;
    int camUsed   = 0;
    int audioWr   = 0;
    int64_t audSamps = 0;
    int avDiffMs   = 0;
    int queueSize  = 0;
    int discCnt    = 0;
    int videoMs    = 0;
    int outW = 0, outH = 0;
    bool pipEnabled = false;
    bool micEnabled = false;
    int pipW = 0, pipH = 0, pipX = 0, pipY = 0;
};
