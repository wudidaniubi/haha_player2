#pragma once
#include <QObject>
#include <QTcpSocket>

class DanmakuClient : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool connected READ connected NOTIFY connectedChanged)
public:
    explicit DanmakuClient(QObject* parent = nullptr);
    Q_INVOKABLE void connectToServer(const QString& host, int port = 8081);
    Q_INVOKABLE void disconnectFromServer();
    Q_INVOKABLE void sendDanmaku(const QString& user, const QString& text);
    bool connected() const { return m_connected; }
signals:
    void connectedChanged();
    void danmakuReceived(const QString& user, const QString& text, const QString& timeStr);
    void errorOccurred(const QString& msg);
private slots:
    void onConnected();
    void onDisconnected();
    void onReadyRead();
    void onError(QAbstractSocket::SocketError);
private:
    QTcpSocket* m_socket = nullptr;
    bool m_connected = false;
    QByteArray m_readBuf;
};
