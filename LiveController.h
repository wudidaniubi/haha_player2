#pragma once
#include <QObject>
#include <QString>
#include <QTimer>
#include <thread>
#include <atomic>

class IVideoRenderer;
class QQuickItem;
struct LiveConfig;
class LiveApp;

class LiveController : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool running READ running NOTIFY runningChanged)
    Q_PROPERTY(QString stateText READ stateText NOTIFY stateChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY errorChanged)
    Q_PROPERTY(int encFps READ encFps NOTIFY statsChanged)
    Q_PROPERTY(int audioWr READ audioWr NOTIFY statsChanged)
    Q_PROPERTY(int avDiff READ avDiff NOTIFY statsChanged)
    Q_PROPERTY(int queueSize READ queueSize NOTIFY statsChanged)
    Q_PROPERTY(QString url READ url WRITE setUrl NOTIFY paramsChanged)
    Q_PROPERTY(int outW READ outW WRITE setOutW NOTIFY paramsChanged)
    Q_PROPERTY(int outH READ outH WRITE setOutH NOTIFY paramsChanged)
    Q_PROPERTY(int fps READ fps WRITE setFps NOTIFY paramsChanged)
    Q_PROPERTY(int bitrateKbps READ bitrateKbps WRITE setBitrateKbps NOTIFY paramsChanged)
    Q_PROPERTY(int gop READ gop WRITE setGop NOTIFY paramsChanged)
    Q_PROPERTY(bool pipEnabled READ pipEnabled WRITE setPipEnabled NOTIFY paramsChanged)
    Q_PROPERTY(bool micEnabled READ micEnabled WRITE setMicEnabled NOTIFY paramsChanged)
    Q_PROPERTY(int pipX READ pipX NOTIFY paramsChanged)
    Q_PROPERTY(int pipY READ pipY NOTIFY paramsChanged)
    Q_PROPERTY(int pipW READ pipW NOTIFY paramsChanged)
    Q_PROPERTY(int pipH READ pipH NOTIFY paramsChanged)
    Q_PROPERTY(float micGain READ micGain WRITE setMicGain NOTIFY paramsChanged)
    Q_PROPERTY(float noiseGate READ noiseGate WRITE setNoiseGate NOTIFY paramsChanged)

public:
    explicit LiveController(QObject* parent = nullptr);
    ~LiveController() override;

    Q_INVOKABLE void startLive();
    Q_INVOKABLE void stopLive();
    Q_INVOKABLE bool validateParams();
    Q_INVOKABLE void applyPreset(const QString& name);
    Q_INVOKABLE void setRuntimePipEnabled(bool enabled);
    Q_INVOKABLE void setRuntimeMicEnabled(bool enabled);
    Q_INVOKABLE void setPreviewRenderer(QQuickItem* item);
    Q_INVOKABLE void clearPreviewRenderer();
    Q_INVOKABLE void setRuntimePipRect(int x, int y, int w, int h);

    QString url() const { return m_url; }
    void setUrl(const QString& u);

    int outW() const { return m_outW; }
    void setOutW(int w) { m_outW = w & ~1; emit paramsChanged(); }
    int outH() const { return m_outH; }
    void setOutH(int h) { m_outH = h & ~1; emit paramsChanged(); }

    int fps() const { return m_fps; }
    void setFps(int v) { m_fps = v; emit paramsChanged(); }

    int bitrateKbps() const { return m_bitrateKbps; }
    void setBitrateKbps(int v) { m_bitrateKbps = v; emit paramsChanged(); }

    int gop() const { return m_gop; }
    void setGop(int v) { m_gop = v; emit paramsChanged(); }

    bool pipEnabled() const { return m_pipEnabled; }
    void setPipEnabled(bool e) { m_pipEnabled = e; emit paramsChanged(); }

    bool micEnabled() const { return m_micEnabled; }
    void setMicEnabled(bool e) { m_micEnabled = e; emit paramsChanged(); }

    int pipX() const { return m_pipX; }
    int pipY() const { return m_pipY; }
    int pipW() const { return m_pipW; }
    int pipH() const { return m_pipH; }

    float micGain() const { return m_micGain; }
    void setMicGain(float g);
    float noiseGate() const { return m_noiseGate; }
    void setNoiseGate(float g);

    bool running()   const { return m_running; }
    QString stateText() const { return m_stateText; }
    QString lastError() const { return m_lastError; }
    int encFps()    const { return m_encFps; }
    int audioWr()   const { return m_audioWr; }
    int avDiff()    const { return m_avDiff; }
    int queueSize() const { return m_queueSize; }

signals:
    void runningChanged();
    void stateChanged();
    void errorChanged();
    void statsChanged();
    void paramsChanged();

private slots:
    void onInitFailed(int sessionId, const QString& msg);
    void onLiveFinished(int sessionId);
    void refreshStats();

private:
    void setStateText(const QString& s);
    void cleanupApp();

    LiveConfig* m_config   = nullptr;
    LiveApp*    m_app      = nullptr;
    QTimer*     m_statsTimer = nullptr;
    std::thread m_liveThread;
    bool m_running   = false;
    bool m_starting  = false;
    bool m_stopping  = false;
    int  m_sessionId = 0;

    QString m_url = "rtmp://localhost/live/test";
    int m_outW = 1280, m_outH = 800;
    int m_fps = 30, m_bitrateKbps = 4000, m_gop = 15;
    bool m_pipEnabled = true, m_micEnabled = true;
    int m_pipX = 940, m_pipY = 600, m_pipW = 320, m_pipH = 180;
    float m_micGain = 1.0f, m_noiseGate = 0.001f;

    QString m_stateText{"Idle"};
    QString m_lastError;
    int m_encFps    = 0;
    int m_audioWr   = 0;
    int m_avDiff    = 0;
    int m_queueSize = 0;
    IVideoRenderer* m_previewRenderer = nullptr;
};
