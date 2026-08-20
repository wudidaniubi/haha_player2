#include "LiveApp.h"
#include "LiveConfig.h"
#include "LiveSession.h"
#include "IVideoRenderer.h"
#include "Logger.h"
#include <thread>
#include <windows.h>

LiveApp::~LiveApp() { stop(); }

Result LiveApp::init(const LiveConfig& cfg) {
    m_cfg = cfg;
    m_session = new LiveSession(m_cfg);
    if (!m_session->start()) {
        m_lastError = m_session->getLastError();
        delete m_session;
        m_session = nullptr;
        return Result::fail(ErrorCode::SessionStartFailed, m_lastError);
    }
    return Result::ok();
}

int LiveApp::run() {
    if (!m_session) return 1;
    m_session->run();
    m_session->stop();
    delete m_session;
    m_session = nullptr;
    return 0;
}

int LiveApp::runTestStop() {
    if (!m_session) return 1;
    Logger::info("[TestStop] started\n");

    std::thread stopper([this]() {
        Sleep(3000);
        Logger::info("[TestStop] requestStop()\n");
        m_session->requestStop();
    });

    m_session->run();
    Logger::info("[TestStop] run returned\n");

    if (stopper.joinable()) stopper.join();

    m_session->stop();
    Logger::info("[TestStop] first stop done\n");

    m_session->stop();
    Logger::info("[TestStop] second stop done\n");

    delete m_session;
    m_session = nullptr;
    return 0;
}

void LiveApp::requestStop() {
    if (m_session) m_session->requestStop();
}

LiveStats LiveApp::getStats() const {
    if (m_session) return m_session->getStats();
    return {};
}

void LiveApp::setPipMuted(bool muted) {
    if (m_session) m_session->setPipMuted(muted);
}
void LiveApp::setMicMuted(bool muted) {
    if (m_session) m_session->setMicMuted(muted);
}

void LiveApp::setPreviewRenderer(IVideoRenderer* r) {
    if (m_session) m_session->setPreviewRenderer(r);
}

void LiveApp::setRuntimePipRect(int x, int y, int w, int h) {
    if (m_session) m_session->setRuntimePipRect(x, y, w, h);
}

void LiveApp::setMicGain(float g)   { if (m_session) m_session->setMicGain(g); }
void LiveApp::setNoiseGate(float g) { if (m_session) m_session->setNoiseGate(g); }

void LiveApp::stop() {
    if (!m_session) return;
    m_session->stop();
    delete m_session;
    m_session = nullptr;
}
