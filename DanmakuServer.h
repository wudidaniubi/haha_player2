#pragma once
#include <QObject>
#include <QTcpServer>
#include <QList>

class QTcpSocket;

class DanmakuServer : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool running READ running NOTIFY runningChanged)
public:
    explicit DanmakuServer(QObject* parent = nullptr);
    Q_INVOKABLE bool startServer(int port = 8081);
    Q_INVOKABLE void stopServer();
    bool running() const { return m_running; }
signals:
    void runningChanged();
    void errorOccurred(const QString& msg);
private slots:
    void onNewConnection();
    void onReadyRead();
    void onClientDisconnected();
private:
    QTcpServer* m_server = nullptr;
    QList<QTcpSocket*> m_clients;
    bool m_running = false;
};
