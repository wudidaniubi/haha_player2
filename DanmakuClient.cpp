#include "DanmakuClient.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QDateTime>

DanmakuClient::DanmakuClient(QObject* parent) : QObject(parent) {}

void DanmakuClient::connectToServer(const QString& host, int port) {
    qDebug("[DANMAKU_CLIENT] connect host=%s port=%d", qPrintable(host), port);
    if (m_socket) { m_socket->deleteLater(); }
    m_socket = new QTcpSocket(this);
    connect(m_socket, &QTcpSocket::connected, this, &DanmakuClient::onConnected);
    connect(m_socket, &QTcpSocket::disconnected, this, &DanmakuClient::onDisconnected);
    connect(m_socket, &QTcpSocket::readyRead, this, &DanmakuClient::onReadyRead);
    connect(m_socket, &QTcpSocket::errorOccurred, this, &DanmakuClient::onError);
    m_socket->connectToHost(host, port);
}

void DanmakuClient::disconnectFromServer() {
    if (m_socket) m_socket->disconnectFromHost();
}

void DanmakuClient::sendDanmaku(const QString& user, const QString& text) {
    if (!m_connected || text.trimmed().isEmpty()) return;
    QJsonObject obj;
    obj["user"] = user.isEmpty() ? "guest" : user;
    obj["text"] = text;
    obj["time"] = QDateTime::currentSecsSinceEpoch();
    QByteArray data = QJsonDocument(obj).toJson(QJsonDocument::Compact) + '\n';
    m_socket->write(data);
}

void DanmakuClient::onConnected() {
    m_connected = true; m_readBuf.clear(); emit connectedChanged();
}

void DanmakuClient::onDisconnected() {
    m_connected = false; emit connectedChanged();
}

void DanmakuClient::onReadyRead() {
    m_readBuf.append(m_socket->readAll());
    while (true) {
        int idx = m_readBuf.indexOf('\n');
        if (idx < 0) break;
        QByteArray line = m_readBuf.left(idx).trimmed();
        m_readBuf.remove(0, idx + 1);
        if (line.isEmpty()) continue;
        QJsonDocument doc = QJsonDocument::fromJson(line);
        if (!doc.isObject()) continue;
        QJsonObject obj = doc.object();
        QString user = obj["user"].toString();
        QString text = obj["text"].toString();
        if (user.isEmpty()) user = "guest";
        if (text.isEmpty()) continue;
        qint64 t = (qint64)obj["time"].toDouble();
        QString ts = QDateTime::fromSecsSinceEpoch(t).toString("hh:mm:ss");
        emit danmakuReceived(user, text, ts);
    }
}

void DanmakuClient::onError(QAbstractSocket::SocketError) {
    if (m_socket) emit errorOccurred(m_socket->errorString());
}
