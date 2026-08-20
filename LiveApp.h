#pragma once
#include "LiveConfig.h"
#include "LiveTypes.h"
#include "Result.h"
#include <string>

class IVideoRenderer;
class LiveSession;

class LiveApp {
public:
    LiveApp() = default;
    ~LiveApp();

    Result init(const LiveConfig& cfg);
    int run();
    int runTestStop();
    void stop();
    void requestStop();
    LiveStats getStats() const;
    void setPipMuted(bool muted);
    void setMicMuted(bool muted);
    void setPreviewRenderer(IVideoRenderer* r);
    void setRuntimePipRect(int x, int y, int w, int h);
    void setMicGain(float g);
    void setNoiseGate(float g);
    std::string lastError() const { return m_lastError; }

private:
    LiveConfig  m_cfg;
    LiveSession* m_session = nullptr;
    std::string m_lastError;
};
