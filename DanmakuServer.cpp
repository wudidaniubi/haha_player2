#include "DanmakuServer.h"
#include <QTcpSocket>
#include <utility>

DanmakuServer::DanmakuServer(QObject* parent) : QObject(parent) {}

bool DanmakuServer::startServer(int port) {
    if (m_running) return false;
    m_server = new QTcpServer(this);
    if (!m_server->listen(QHostAddress::Any, port)) {
        emit errorOccurred("Port " + QString::number(port) + ": " + m_server->errorString());
        delete m_server; m_server = nullptr;
        return false;
    }
    connect(m_server, &QTcpServer::newConnection, this, &DanmakuServer::onNewConnection);
    m_running = true;
    emit runningChanged();
    return true;
}

void DanmakuServer::stopServer() {
    for (auto* c : std::as_const(m_clients)) c->disconnectFromHost();
    m_clients.clear();
    if (m_server) { m_server->close(); delete m_server; m_server = nullptr; }
    m_running = false;
    emit runningChanged();
}

void DanmakuServer::onNewConnection() {
    while (auto* sock = m_server->nextPendingConnection()) {
        connect(sock, &QTcpSocket::readyRead, this, &DanmakuServer::onReadyRead);
        connect(sock, &QTcpSocket::disconnected, this, &DanmakuServer::onClientDisconnected);
        m_clients.append(sock);
    }
}

void DanmakuServer::onReadyRead() {
    auto* s = qobject_cast<QTcpSocket*>(sender());
    if (!s) return;
    while (s->canReadLine()) {
        QByteArray line = s->readLine().trimmed();
        if (line.isEmpty()) continue;
        // broadcast to all clients
        QByteArray framed = line + '\n';
        for (auto* c : std::as_const(m_clients)) {
            if (c->state() == QAbstractSocket::ConnectedState)
                c->write(framed);
        }
    }
}

void DanmakuServer::onClientDisconnected() {
    auto* s = qobject_cast<QTcpSocket*>(sender());
    if (s) { m_clients.removeAll(s); s->deleteLater(); }
}
