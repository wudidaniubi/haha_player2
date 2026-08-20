#pragma once
#include "Logger.h"
#include <string>
#include <cstdio>
#include <cstdlib>

struct LiveConfig {
    std::string url = "rtmp://localhost/live/test";
    int outW = 1280, outH = 800;
    int fps = 30, bitrate = 4000000, gop = 15;
    int pipW = 320, pipH = 180, pipX = -1, pipY = -1;
    int pipMarginR = 20, pipMarginB = 20;
    bool enablePip = true, enableMic = true;

    bool validate() {
        outW &= ~1; outH &= ~1;
        pipW &= ~1; pipH &= ~1;
        if (pipX >= 0) pipX &= ~1;
        if (pipY >= 0) pipY &= ~1;
        if (outW <= 0 || outH <= 0) { Logger::error("Error: invalid output size\n"); return false; }
        if (fps <= 0)  { Logger::error("Error: fps must be > 0\n"); return false; }
        if (gop <= 0)  { Logger::error("Error: gop must be > 0\n"); return false; }
        if (bitrate <= 0) { Logger::error("Error: bitrate must be > 0\n"); return false; }
        if (enablePip) {
            if (pipX < 0) pipX = outW - pipW - pipMarginR;
            if (pipY < 0) pipY = outH - pipH - pipMarginB;
            pipX &= ~1; pipY &= ~1;
            if (pipW <= 0 || pipH <= 0) { Logger::error("Error: pip size must be > 0\n"); return false; }
            if (pipX < 0 || pipY < 0) { Logger::error("Error: pip position out of bounds\n"); return false; }
            if (pipX + pipW > outW || pipY + pipH > outH) {
                Logger::error("Error: pip (%dx%d@%d,%d) exceeds output %dx%d\n",
                       pipW, pipH, pipX, pipY, outW, outH);
                return false;
            }
        }
        return true;
    }

    void print() const {
        Logger::info("Config: url=%s out=%dx%d fps=%d br=%dk gop=%d\n",
               url.c_str(), outW, outH, fps, bitrate/1000, gop);
        if (enablePip)
            Logger::info("        pip=on %dx%d@(%d,%d)\n", pipW, pipH, pipX, pipY);
        else
            Logger::info("        pip=off\n");
        Logger::info("        mic=%s\n", enableMic ? "on" : "off");
    }

};
