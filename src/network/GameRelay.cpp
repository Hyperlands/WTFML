/**
 * @file GameRelay.cpp
 * @brief 游戏中转的双向转发与背压。
 */

#include "GameRelay.hpp"

#include "LanDiscovery.hpp"

#include <QCoreApplication>
#include <QHostAddress>
#include <QTcpSocket>

namespace Network {
namespace {

/// 一个方向最多积压这么多字节：对端收得慢时停止读，由 TCP 把压力传回发送方。
constexpr qint64 kHighWater = 1024 * 1024;

void pump(QTcpSocket *from, QTcpSocket *to) {
    if (from == nullptr || to == nullptr || to->state() != QAbstractSocket::ConnectedState) return;
    while (from->bytesAvailable() > 0 && to->bytesToWrite() < kHighWater) to->write(from->read(64 * 1024));
}

}  // namespace

void GameRelay::open(quint64 id, qintptr descriptor, quint16 gamePort) {
    auto *guest = new QTcpSocket(this);
    auto *game = new QTcpSocket(this);
    m_pipes.insert(id, {guest, game});
    if (!guest->setSocketDescriptor(descriptor) ||
        (m_localOnly && !LanDiscovery::isFromThisMachine(guest->peerAddress()))) {
        finish(id);
        return;
    }
    const QPointer<QTcpSocket> guestPtr(guest);
    const QPointer<QTcpSocket> gamePtr(game);
    guest->setReadBufferSize(kHighWater);
    game->setReadBufferSize(kHighWater);
    guest->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    connect(game, &QTcpSocket::connected, this, [guestPtr, gamePtr] {
        gamePtr->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        pump(guestPtr, gamePtr);
    });
    connect(guest, &QTcpSocket::readyRead, this, [guestPtr, gamePtr] { pump(guestPtr, gamePtr); });
    connect(game, &QTcpSocket::bytesWritten, this, [guestPtr, gamePtr] { pump(guestPtr, gamePtr); });
    connect(game, &QTcpSocket::readyRead, this, [guestPtr, gamePtr] { pump(gamePtr, guestPtr); });
    connect(guest, &QTcpSocket::bytesWritten, this, [guestPtr, gamePtr] { pump(gamePtr, guestPtr); });
    // 一头断开：剩下的数据交给另一头，写完再关（踢人时的「你已被踢出」就在最后这一段里）。
    connect(guest, &QTcpSocket::disconnected, this, [this, id, guestPtr, gamePtr] {
        if (gamePtr && gamePtr->state() == QAbstractSocket::ConnectedState) {
            gamePtr->write(guestPtr->readAll());
            gamePtr->disconnectFromHost();
        }
        if (!gamePtr || gamePtr->state() != QAbstractSocket::ClosingState) finish(id);
    });
    connect(game, &QTcpSocket::disconnected, this, [this, id, guestPtr, gamePtr] {
        if (guestPtr && guestPtr->state() == QAbstractSocket::ConnectedState) {
            guestPtr->write(gamePtr->readAll());
            guestPtr->disconnectFromHost();
        }
        if (!guestPtr || guestPtr->state() != QAbstractSocket::ClosingState) finish(id);
    });
    connect(game, &QTcpSocket::errorOccurred, this, [this, id, gamePtr] {
        if (gamePtr->state() != QAbstractSocket::ConnectedState) finish(id);
    });
    game->connectToHost(QHostAddress::LocalHost, gamePort);
}

void GameRelay::finish(quint64 id) {
    const auto it = m_pipes.constFind(id);
    if (it == m_pipes.constEnd()) return;
    const Pipe pipe = *it;
    m_pipes.erase(it);
    for (QTcpSocket *socket : {pipe.guest.data(), pipe.game.data()}) {
        if (socket == nullptr) continue;
        socket->disconnect(this);
        socket->abort();
        socket->deleteLater();
    }
    emit closed(id);
}

void GameRelay::close(quint64 id) { finish(id); }

void GameRelay::closeAll() {
    const QList<quint64> ids = m_pipes.keys();
    for (const quint64 id : ids) finish(id);
}

LocalGamePort::LocalGamePort(QObject *parent) : QTcpServer(parent), m_relay(new GameRelay(true)) {
    m_relay->moveToThread(&m_thread);
    connect(&m_thread, &QThread::finished, m_relay, &QObject::deleteLater);
    m_thread.start();
}

LocalGamePort::~LocalGamePort() {
    close();
    m_thread.quit();
    m_thread.wait();
}

bool LocalGamePort::isFree(quint16 port) {
    QTcpServer loopback;
    if (!loopback.listen(QHostAddress::LocalHost, port)) return false;
    loopback.close();
    return QTcpServer().listen(QHostAddress::AnyIPv4, port);
}

bool LocalGamePort::open(quint16 port, QString *problem) {
    if (isListening() && serverPort() == port) return true;
    close();
    if (isFree(port) && listen(QHostAddress::AnyIPv4, port)) return true;
    if (problem) *problem = QCoreApplication::translate("ServerCheck", "端口 %1 已被占用").arg(port);
    return false;
}

void LocalGamePort::incomingConnection(qintptr descriptor) {
    QMetaObject::invokeMethod(m_relay, [relay = m_relay, id = ++m_next, descriptor, target = m_target] {
        relay->open(id, descriptor, target);
    });
}

}  // namespace Network
