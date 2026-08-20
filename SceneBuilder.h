#pragma once

struct LiveConfig;
struct SceneConfig;

struct SceneBuilder {
    static SceneConfig buildFromLiveConfig(const LiveConfig& cfg);
};
