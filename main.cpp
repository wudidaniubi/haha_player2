// 🌟 这句“符咒”必须放在绝对的第一行！让 SDL 放弃接管 main 函数
#define SDL_MAIN_HANDLED

#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QLoggingCategory>
#include "Logger.h"
#include "LiveController.h"
#include "VodController.h"
#include "VideoRenderItem.h"
#include "DownloadManager.h"
#include "DanmakuServer.h"
#include "DanmakuClient.h"
#include "LogController.h"
#ifdef _MSC_VER
#include "D3D11Renderer.h"
#endif

extern "C" {
#include <libavutil/log.h>
}

int main(int argc, char *argv[])
{
    // 🌟 核心一：强制 Qt 6 使用 OpenGL 渲染引擎！
    // 注意：这一句必须写在 QGuiApplication 实例化之前！
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);

    // 🌟 核心升级：日志多线程整容格式！
    qputenv("QT_MESSAGE_PATTERN",
            QByteArray("%{time yyyy-MM-dd hh:mm:ss.zzz} [%{type}] [%{category}] (🧵 Thread:0x%{threadid}) -> %{message}"));

    Logger::initFileLogging();

    int ret = 0;
    {
        QGuiApplication app(argc, argv);

        // ── CLI 参数解析：--quiet / --log-level / --no-stats ──
        bool quiet = false, noStats = false;
        QString logLevelStr;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--quiet") == 0) {
                quiet = true;
            } else if (strcmp(argv[i], "--no-stats") == 0) {
                noStats = true;
            } else if (strcmp(argv[i], "--log-level") == 0 && i + 1 < argc) {
                logLevelStr = QString::fromLocal8Bit(argv[++i]);
            }
        }

        if (noStats) {
            Logger::setStatsEnabled(false);
        }

        if (quiet) {
            Logger::setLevel(LogLevel::Error);
            Logger::setStatsEnabled(false);
            av_log_set_level(AV_LOG_ERROR);
            QLoggingCategory::setFilterRules("*.debug=false\n*.warning=false\n*.critical=true");
        } else if (!logLevelStr.isEmpty()) {
            if (logLevelStr == "warn")
                Logger::setLevel(LogLevel::Warn);
            else if (logLevelStr == "error")
                Logger::setLevel(LogLevel::Error);
        }

        if (!quiet) {
            av_log_set_level(AV_LOG_WARNING);
        }

        static auto oldHandler = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext& ctx, const QString& msg) {
            LogCategory cat = LogCategory::General;
            if (ctx.category) {
                const char* c = ctx.category;
                if (strstr(c, "qml") || strstr(c, "QML") || strstr(c, "quick"))
                    cat = LogCategory::UI;
                else if (strstr(c, "network") || strstr(c, "socket"))
                    cat = LogCategory::Network;
                else if (strstr(c, "media.vod"))
                    cat = LogCategory::Vod;
                else if (strstr(c, "media.live"))
                    cat = LogCategory::Live;
            }
            switch (type) {
                case QtDebugMsg:    Logger::debug(cat, "%s", qPrintable(msg)); break;
                case QtWarningMsg:  Logger::warn(cat, "%s", qPrintable(msg));  break;
                case QtCriticalMsg:
                case QtFatalMsg:    Logger::error(cat, "%s", qPrintable(msg)); break;
                default: break;
            }
        });
        Q_UNUSED(oldHandler)

        if (!quiet) {
            QLoggingCategory::setFilterRules(
                "media.vod.debug=true\n"
                "media.live.debug=true\n"
                "*.warning=true"
                );
        }

        QQuickStyle::setStyle("Basic");

        VodController* vodController = new VodController(&app);
        LiveController* liveController = new LiveController(&app);
        DownloadManager* downloadManager = new DownloadManager(&app);
        LogController* logController = new LogController(&app);

        QQmlApplicationEngine engine;

        QSurfaceFormat fmt;
        fmt.setRenderableType(QSurfaceFormat::OpenGL);
        fmt.setProfile(QSurfaceFormat::CompatibilityProfile);
        QSurfaceFormat::setDefaultFormat(fmt);
        qputenv("QT_OPENGL", "desktop");
        QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);

    #ifdef _MSC_VER
        qmlRegisterType<D3D11Renderer>("AppPlayer", 1, 0, "VideoRenderer");
        qmlRegisterType<VideoRenderItem>("AppPlayer", 1, 0, "GlVideoRenderer");
    #else
        qmlRegisterType<VideoRenderItem>("AppPlayer", 1, 0, "VideoRenderer");
    #endif

        engine.rootContext()->setContextProperty("VodController", vodController);
        engine.rootContext()->setContextProperty("liveController", liveController);
        auto* danmakuServer = new DanmakuServer(&app);
        auto* danmakuClient = new DanmakuClient(&app);
        engine.rootContext()->setContextProperty("danmakuServer", danmakuServer);
        engine.rootContext()->setContextProperty("danmakuClient", danmakuClient);
        engine.rootContext()->setContextProperty("DownloadManager", downloadManager);
        engine.rootContext()->setContextProperty("logController", logController);

        QObject::connect(&app, &QCoreApplication::aboutToQuit, vodController,
            [vodController]() { vodController->stopPlayVod(); }, Qt::DirectConnection);

        QObject::connect(
            &engine,
            &QQmlApplicationEngine::objectCreationFailed,
            &app,
            []() { QCoreApplication::exit(-1); },
            Qt::QueuedConnection);

        engine.loadFromModule("haha_player", "Main");

        Logger::info("APP_EXEC_ENTER");
        ret = app.exec();
        Logger::info("APP_EXEC_RETURNED ret=%d", ret);
    } // QApplication + all parented QObjects destroyed here → VOD_DTOR etc.

    qInstallMessageHandler(nullptr);
    Logger::info("LOG_SHUTDOWN");
    Logger::shutdown();
    return ret;
}
