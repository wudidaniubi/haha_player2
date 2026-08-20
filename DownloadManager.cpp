#include "DownloadManager.h"
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>

DownloadManager::DownloadManager(QObject *parent) : QObject(parent) {}

void DownloadManager::startDownload(const QString& url, const QString& saveDir, const QString& cookiesPath)
{
    if (m_running) return;

    QString ytdlpPath = QCoreApplication::applicationDirPath() + "/yt-dlp.exe";
    if (!QFileInfo::exists(ytdlpPath))
        ytdlpPath = "C:/Users/25786/Desktop/BilibiliDownloader/yt-dlp.exe";

    QString actualCookies = cookiesPath.isEmpty()
        ? "C:/Users/25786/Desktop/BilibiliDownloader/cookies.txt"
        : cookiesPath;
    QString outputTmpl = saveDir + "/%(title)s.%(ext)s";

    m_process = new QProcess(this);
    m_process->setProcessChannelMode(QProcess::MergedChannels);
    m_allOutput.clear();

    connect(m_process, &QProcess::readyRead, this, &DownloadManager::onReadyRead);
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError err) {
        emit downloadFailed("进程错误: " + QString::number(err) + " - " + m_process->errorString());
    });
    connect(m_process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        this, [this](int exitCode, QProcess::ExitStatus) {
            m_running = false;
            emit isDownloadingChanged();
            if (exitCode == 0 && !m_filePath.isEmpty()) {
                emit downloadFinished(m_filePath);
            } else {
                emit downloadFailed("退出码: " + QString::number(exitCode) + "\n最后输出:\n" + m_allOutput.right(500));
            }
            m_process->deleteLater();
            m_process = nullptr;
        });

    QStringList args;
    args << "--cookies" << actualCookies
         << "-f" << "bv*+ba/b"    // 最佳视频+音频合并
         << "--merge-output-format" << "mp4"
         << "-o" << outputTmpl
         << "--progress"
         << "--no-colors"
         << url;

    m_running = true;
    m_lastPercent = 0;
    m_filePath.clear();
    emit isDownloadingChanged();

    m_process->start(ytdlpPath, args);
}

void DownloadManager::cancelDownload()
{
    if (m_process && m_running) {
        m_process->kill();
        m_running = false;
        emit isDownloadingChanged();
    }
}

void DownloadManager::onReadyRead()
{
    QString data = QString::fromLocal8Bit(m_process->readAll());
    m_allOutput += data;
    QStringList lines = data.split('\n', Qt::SkipEmptyParts);

    // 解析下载进度: [download]  50.0% of ~200.00MiB at  5.00MiB/s
    QRegularExpression re(R"(\[download\]\s+(\d+\.?\d*)%.*at\s+(\S+))");
    for (const QString& line : lines) {
        auto match = re.match(line);
        if (match.hasMatch()) {
            int percent = match.captured(1).toInt();
            QString speed = match.captured(2) + "/s";
            if (percent != m_lastPercent) {
                m_lastPercent = percent;
                emit progressChanged(percent, speed);
            }
        }

        // 解析输出文件名: [download] Destination: 或 [Merger] Merging formats into "..."
        if (line.contains("[download] Destination:")) {
            m_filePath = line.section("Destination:", 1).trimmed();
        } else if (line.contains("[Merger]") && line.contains("\"")) {
            // [Merger] Merging formats into "D:/path/video.mp4"
            int q1 = line.indexOf('"');
            int q2 = line.lastIndexOf('"');
            if (q1 >= 0 && q2 > q1)
                m_filePath = line.mid(q1 + 1, q2 - q1 - 1);
        }
    }
}
