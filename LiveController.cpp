#include "LiveController.h"
#include "LiveConfig.h"
#include "LiveApp.h"
#include "IVideoRenderer.h"
#include "Logger.h"
#include <QQuickItem>

LiveController::LiveController(QObject* parent) : QObject(parent) {
    m_config = new LiveConfig();
    m_statsTimer = new QTimer(this);
    m_statsTimer->setInterval(500);
    connect(m_statsTimer, &QTimer::timeout, this, &LiveController::refreshStats);
}

LiveController::~LiveController() {
    m_statsTimer->stop();
    if (m_app) m_app->requestStop();
    if (m_liveThread.joinable()) m_liveThread.join();
    cleanupApp();
    delete m_config;
}

void LiveController::setMicGain(float g)   { m_micGain = g; emit paramsChanged(); if (m_app && m_running) m_app->setMicGain(g); }
void LiveController::setNoiseGate(float g) { m_noiseGate = g; emit paramsChanged(); if (m_app && m_running) m_app->setNoiseGate(g); }

void LiveController::setUrl(const QString& u) { m_url = u; emit paramsChanged(); }

bool LiveController::validateParams() {
    if (m_url.isEmpty()) { m_lastError = "URL cannot be empty"; emit errorChanged(); return false; }
    if (m_outW <= 0 || m_outH <= 0) { m_lastError = "Resolution must be > 0"; emit errorChanged(); return false; }
    if (m_fps <= 0) { m_lastError = "FPS must be > 0"; emit errorChanged(); return false; }
    if (m_bitrateKbps <= 0) { m_lastError = "Bitrate must be > 0"; emit errorChanged(); return false; }
    if (m_gop <= 0) { m_lastError = "GOP must be > 0"; emit errorChanged(); return false; }
    return true;
}

void LiveController::applyPreset(const QString& name) {
    if (name == "smooth") {
        setOutW(854); setOutH(480); setFps(25); setBitrateKbps(1000); setGop(25);
    } else if (name == "sd") {
        setOutW(960); setOutH(540); setFps(25); setBitrateKbps(1500); setGop(25);
    } else if (name == "lan") {
        setOutW(1280); setOutH(720); setFps(25); setBitrateKbps(2000); setGop(25);
    }
}

void LiveController::startLive() {
    Logger::info("[LIVE_CTRL] start requested\n");
    if (m_running || m_starting || m_stopping) {
        Logger::info("[LIVE_CTRL] start ignored (r=%d s=%d p=%d)\n",
                     (int)m_running, (int)m_starting, (int)m_stopping);
        return;
    }
    m_starting = true;

    if (!validateParams()) {
        setStateText("Error"); m_starting = false;
        return;
    }

    if (m_liveThread.joinable()) m_liveThread.join();

    m_lastError.clear();
    emit errorChanged();

    m_config->url = m_url.toStdString();
    m_config->outW = m_outW; m_config->outH = m_outH;
    m_config->fps = m_fps;
    m_config->bitrate = m_bitrateKbps * 1000;
    m_config->gop = m_gop;
    m_config->enablePip = m_pipEnabled;
    m_config->enableMic = m_micEnabled;
    m_config->validate();

    int sid = ++m_sessionId;
    m_stopping = false;
    m_running  = true;
    setStateText("Starting");
    emit runningChanged();
    Logger::info("[LIVE_CTRL] start worker launched\n");

    m_liveThread = std::thread([this, sid]() {
        auto* app = new LiveApp();
        Result r = app->init(*m_config);
        if (!r.success) {
            delete app;
            QMetaObject::invokeMethod(this, [this, sid, msg = QString::fromStdString(r.message)]() {
                onInitFailed(sid, msg);
            }, Qt::QueuedConnection);
            return;
        }

        QMetaObject::invokeMethod(this, [this, sid, app]() {
            if (sid != m_sessionId) { delete app; return; }
            m_app = app;
            if (m_previewRenderer) m_app->setPreviewRenderer(m_previewRenderer);
            m_statsTimer->start();
            setStateText("Running");
        }, Qt::QueuedConnection);

        app->run();

        QMetaObject::invokeMethod(this, [this, sid]() {
            onLiveFinished(sid);
        }, Qt::QueuedConnection);
    });
}

void LiveController::onInitFailed(int sessionId, const QString& msg) {
    if (sessionId != m_sessionId) return;
    if (m_liveThread.joinable()) m_liveThread.join();

    m_lastError = msg;
    Logger::error("LiveController: init failed: %s\n", msg.toUtf8().constData());
    emit errorChanged();
    m_running = false;
    m_starting = false;
    m_stopping = false;
    setStateText("Error");
    emit runningChanged();
}

void LiveController::stopLive() {
    Logger::info("[LIVE_CTRL] stop requested\n");
    if (!m_running || m_stopping) {
        Logger::info("[LIVE_CTRL] stop ignored (r=%d p=%d)\n", (int)m_running, (int)m_stopping);
        return;
    }
    m_stopping = true;
    setStateText("Stopping");
    Logger::info("[LIVE_CTRL] requestStop sent\n");
    if (m_app) m_app->requestStop();
}

void LiveController::onLiveFinished(int sessionId) {
    if (sessionId != m_sessionId) return;

    m_statsTimer->stop();
    if (m_liveThread.joinable()) m_liveThread.join();
    cleanupApp();

    m_running = false;
    m_starting = false;
    m_stopping = false;
    Logger::info("[LIVE_CTRL] worker finished, cleanup done\n");
    setStateText("Stopped");
    emit runningChanged();
}

void LiveController::cleanupApp() {
    if (m_app) {
        m_app->stop();
        delete m_app;
        m_app = nullptr;
    }
}

void LiveController::refreshStats() {
    if (!m_app || !m_running || m_stopping) return;
    LiveStats s = m_app->getStats();
    bool changed = false;
    if (m_encFps != s.encFps) { m_encFps = s.encFps; changed = true; }
    if (m_audioWr != s.audioWr) { m_audioWr = s.audioWr; changed = true; }
    if (m_avDiff != s.avDiffMs) { m_avDiff = s.avDiffMs; changed = true; }
    if (m_queueSize != s.queueSize) { m_queueSize = s.queueSize; changed = true; }
    if (changed) emit statsChanged();
}

void LiveController::setRuntimePipEnabled(bool enabled) {
    m_pipEnabled = enabled;
    emit paramsChanged();
    if (m_app && m_running) {
        m_app->setPipMuted(!enabled);
    }
}

void LiveController::setRuntimeMicEnabled(bool enabled) {
    m_micEnabled = enabled;
    emit paramsChanged();
    if (m_app && m_running) {
        m_app->setMicMuted(!enabled);
    }
}

void LiveController::setPreviewRenderer(QQuickItem* item) {
    auto* r = dynamic_cast<IVideoRenderer*>(item);
    if (!r && item) {
        Logger::error("LiveController: setPreviewRenderer failed - item is not IVideoRenderer\n");
        return;
    }
    Logger::info("LIVE_PREVIEW_RENDERER_ATTACHED item=%p className=%s objectName=%s\n",
        static_cast<void*>(item),
        item ? item->metaObject()->className() : "null",
        item ? qPrintable(item->objectName()) : "null");
    if (m_app) m_app->setPreviewRenderer(r);
    m_previewRenderer = r;
}

void LiveController::clearPreviewRenderer() {
    if (m_app) m_app->setPreviewRenderer(nullptr);
    m_previewRenderer = nullptr;
}

void LiveController::setRuntimePipRect(int x, int y, int w, int h) {
    m_pipEnabled = true;
    if (w < 80) w = 80; if (h < 60) h = 60;
    x &= ~1; y &= ~1; w &= ~1; h &= ~1;
    m_pipX = x; m_pipY = y; m_pipW = w; m_pipH = h;
    m_config->pipX = x; m_config->pipY = y;
    m_config->pipW = w; m_config->pipH = h;
    emit paramsChanged();
    if (m_app && m_running) {
        m_app->setRuntimePipRect(x, y, w, h);
    }
}

void LiveController::setStateText(const QString& s) {
    if (m_stateText != s) { m_stateText = s; emit stateChanged(); }
}
