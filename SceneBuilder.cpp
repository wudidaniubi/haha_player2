#include "SceneBuilder.h"
#include "LiveConfig.h"
#include "SceneConfig.h"

SceneConfig SceneBuilder::buildFromLiveConfig(const LiveConfig& cfg) {
    SceneConfig sc;
    sc.outW = cfg.outW; sc.outH = cfg.outH;
    sc.videoSources.push_back({true, VideoSourceType::Desktop, "Desktop",
                               {0, 0, cfg.outW, cfg.outH}, true});
    sc.videoSources.push_back({cfg.enablePip, VideoSourceType::Camera, "Camera",
                               {cfg.pipX, cfg.pipY, cfg.pipW, cfg.pipH}, false});
    sc.audioSources.push_back({cfg.enableMic, AudioSourceType::Microphone, "Microphone"});
    return sc;
}
