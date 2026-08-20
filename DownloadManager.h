#pragma once

#include <QObject>
#include <QProcess>
#include <QStringList>

class DownloadManager : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool isDownloading READ isDownloading NOTIFY isDownloadingChanged)
public:
    explicit DownloadManager(QObject *parent = nullptr);

    bool isDownloading() const { return m_running; }

    Q_INVOKABLE void startDownload(const QString& url, const QString& saveDir, const QString& cookiesPath = QString());
    Q_INVOKABLE void cancelDownload();

signals:
    void progressChanged(int percent, const QString& speedStr);
    void downloadFinished(const QString& filePath);
    void downloadFailed(const QString& error);
    void isDownloadingChanged();

private slots:
    void onReadyRead();

private:
    QProcess* m_process = nullptr;
    bool m_running = false;
    QString m_filePath;
    int m_lastPercent = 0;
    QString m_allOutput;
};
