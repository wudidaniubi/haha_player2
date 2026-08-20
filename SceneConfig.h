#pragma once
#include <string>
#include <vector>

struct Rect { int x = 0, y = 0, w = 0, h = 0; };

enum class VideoSourceType { Desktop, Camera };
enum class AudioSourceType { Microphone };

struct VideoSourceConfig {
    bool enabled = false;
    VideoSourceType type = VideoSourceType::Desktop;
    std::string name;
    Rect dstRect;
    bool isBackground = false;
};

struct AudioSourceConfig {
    bool enabled = false;
    AudioSourceType type = AudioSourceType::Microphone;
    std::string name;
};

struct SceneConfig {
    int outW = 1280, outH = 800;
    std::vector<VideoSourceConfig> videoSources;
    std::vector<AudioSourceConfig> audioSources;

    bool hasDesktop() const {
        for (auto& s : videoSources)
            if (s.enabled && s.type == VideoSourceType::Desktop) return true;
        return false;
    }
    bool hasCameraPip() const {
        for (auto& s : videoSources)
            if (s.enabled && s.type == VideoSourceType::Camera) return true;
        return false;
    }
    bool hasMicrophone() const {
        for (auto& s : audioSources)
            if (s.enabled && s.type == AudioSourceType::Microphone) return true;
        return false;
    }
    const VideoSourceConfig* findDesktop() const {
        for (auto& s : videoSources)
            if (s.enabled && s.type == VideoSourceType::Desktop) return &s;
        return nullptr;
    }
    const VideoSourceConfig* findCameraPip() const {
        for (auto& s : videoSources)
            if (s.enabled && s.type == VideoSourceType::Camera) return &s;
        return nullptr;
    }
    const AudioSourceConfig* findMicrophone() const {
        for (auto& s : audioSources)
            if (s.enabled && s.type == AudioSourceType::Microphone) return &s;
        return nullptr;
    }
};
