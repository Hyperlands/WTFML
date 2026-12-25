/**
 * @file ScaffoldingProtocol.cpp
 * @brief Scaffolding 信息协议的帧编解码、房主服务器与房客客户端。
 */

#include "ScaffoldingProtocol.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSysInfo>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUuid>

namespace Network {
namespace {

QString peerKey(const QTcpSocket *socket) {
    QString address = socket->peerAddress().toString();
    if (address.startsWith(QStringLiteral("::ffff:"))) address = address.mid(7);
    return address;
}

QString tr(const char *text) { return QCoreApplication::translate("Network", text); }

constexpr int kPingIntervalMs = 4000;
constexpr int kMaxPingAttempts = 60;
constexpr int kHeartbeatMs = 5000;
constexpr int kRequestTimeoutMs = 3000;

QByteArray bigEndian32(quint32 value) {
    QByteArray bytes(4, Qt::Uninitialized);
    bytes[0] = static_cast<char>((value >> 24) & 0xFF);
    bytes[1] = static_cast<char>((value >> 16) & 0xFF);
    bytes[2] = static_cast<char>((value >> 8) & 0xFF);
    bytes[3] = static_cast<char>(value & 0xFF);
    return bytes;
}

quint32 readBigEndian32(const QByteArray &bytes, int offset) {
    return (static_cast<quint32>(bytes.at(offset) & 0xFF) << 24) |
           (static_cast<quint32>(bytes.at(offset + 1) & 0xFF) << 16) |
           (static_cast<quint32>(bytes.at(offset + 2) & 0xFF) << 8) |
           static_cast<quint32>(bytes.at(offset + 3) & 0xFF);
}

}  // namespace

QByteArray ScaffoldingProtocol::encodeRequest(const QByteArray &type, const QByteArray &body) {
    if (type.size() > 255) return {};
    QByteArray frame;
    frame.append(static_cast<char>(type.size()));
    frame.append(type);
    frame.append(bigEndian32(static_cast<quint32>(body.size())));
    frame.append(body);
    return frame;
}

QByteArray ScaffoldingProtocol::encodeResponse(quint8 status, const QByteArray &body) {
    QByteArray frame;
    frame.append(static_cast<char>(status));
    frame.append(bigEndian32(static_cast<quint32>(body.size())));
    frame.append(body);
    return frame;
}

bool ScaffoldingProtocol::takeRequest(QByteArray &buffer, ScaffoldingRequest *request, QString *problem) {
    if (buffer.size() < 1) return false;
    const int typeLength = static_cast<quint8>(buffer.at(0));
    if (buffer.size() < 1 + typeLength + 4) return false;
    const quint32 bodyLength = readBigEndian32(buffer, 1 + typeLength);
    if (bodyLength > 64 * 1024) {
        if (problem) *problem = tr("请求体过大");
        buffer.clear();
        return false;
    }
    if (buffer.size() < 1 + typeLength + 4 + static_cast<int>(bodyLength)) return false;
    request->type = buffer.mid(1, typeLength);
    request->body = buffer.mid(1 + typeLength + 4, static_cast<int>(bodyLength));
    buffer.remove(0, 1 + typeLength + 4 + static_cast<int>(bodyLength));
    return true;
}

bool ScaffoldingProtocol::takeResponse(QByteArray &buffer, quint8 *status, QByteArray *body,
                                       QString *problem) {
    if (buffer.size() < 5) return false;
    const quint32 bodyLength = readBigEndian32(buffer, 1);
    if (bodyLength > 64 * 1024) {
        if (problem) *problem = tr("响应体过大");
        buffer.clear();
        return false;
    }
    if (buffer.size() < 5 + static_cast<int>(bodyLength)) return false;
    *status = static_cast<quint8>(buffer.at(0));
    *body = buffer.mid(5, static_cast<int>(bodyLength));
    buffer.remove(0, 5 + static_cast<int>(bodyLength));
    return true;
}

QString ScaffoldingProtocol::localMachineId() {
    static const QString id = [] {
        QByteArray seed = QSysInfo::machineUniqueId();
        // shortcut: 拿不到硬件标识时每次启动换一个，同一台机器重开启动器会被当成新成员；目前没见过取不到的机器。
        if (seed.isEmpty()) seed = QUuid::createUuid().toByteArray();
        return QString::fromLatin1(
            QCryptographicHash::hash(QByteArrayLiteral("wtfml-scaffolding:") + seed, QCryptographicHash::Sha256)
                .toHex());
    }();
    return id;
}

// ---------------------------------------------------------------------------
// 房主端
// ---------------------------------------------------------------------------

ScaffoldingInfoServer::ScaffoldingInfoServer(QObject *parent) : QObject(parent) {
    m_server = new QTcpServer(this);
    connect(m_server, &QTcpServer::newConnection, this, &ScaffoldingInfoServer::onNewConnection);
}

ScaffoldingInfoServer::~ScaffoldingInfoServer() { stop(); }

bool ScaffoldingInfoServer::start(const QString &bindAddress, quint16 port, QString *problem) {
    if (m_server->isListening()) stop();
    const QHostAddress address(bindAddress);
    if (!m_server->listen(address, port)) {
        if (problem) *problem = tr("联机信息接口无法监听：%1").arg(m_server->errorString());
        return false;
    }
    return true;
}

void ScaffoldingInfoServer::stop() {
    if (m_server->isListening()) m_server->close();
    // 断开关联的套接字要先摘信号再 abort：stop() 可能发生在 onDisconnected 的
    // deleteLater 之后，直接 disconnectFromHost() 会碰到已经排进删除队列的对象。
    for (QTcpSocket *socket : m_buffers.keys()) {
        if (socket == nullptr) continue;
        socket->disconnect(this);
        socket->abort();
    }
    m_buffers.clear();
    m_peers.clear();
    m_pending.clear();
}

bool ScaffoldingInfoServer::isListening() const { return m_server->isListening(); }

quint16 ScaffoldingInfoServer::listeningPort() const { return m_server->serverPort(); }

void ScaffoldingInfoServer::setServerPort(quint16 port) { m_serverPort = port; }

void ScaffoldingInfoServer::onNewConnection() {
    while (QTcpSocket *socket = m_server->nextPendingConnection()) {
        m_buffers.insert(socket, QByteArray());
        connect(socket, &QTcpSocket::readyRead, this, &ScaffoldingInfoServer::onReadyRead);
        connect(socket, &QTcpSocket::disconnected, this, &ScaffoldingInfoServer::onDisconnected);
        // 套接字归属 QTcpServer，可能在 stop() 之前就被析构；析构时把表项摘掉，
        // 否则 stop() 会拿着悬空指针去 disconnect/abort。
        connect(socket, &QObject::destroyed, this, [this, socket] {
            m_buffers.remove(socket);
            m_peers.remove(socket);
        });
    }
}

void ScaffoldingInfoServer::onReadyRead() {
    auto *socket = qobject_cast<QTcpSocket *>(sender());
    if (socket == nullptr) return;
    m_buffers[socket].append(socket->readAll());
    ScaffoldingRequest request;
    QString problem;
    while (ScaffoldingProtocol::takeRequest(m_buffers[socket], &request, &problem)) handleRequest(socket, request);
    if (!problem.isEmpty()) socket->disconnectFromHost();
}

void ScaffoldingInfoServer::handleRequest(QTcpSocket *socket, const ScaffoldingRequest &request) {
    const QString address = peerKey(socket);
    if (m_banned.contains(address)) {
        socket->disconnectFromHost();
        return;
    }
    // 需房主批准：未批准的连接在任何请求上都先断开（陶瓦房客会每 4 秒重试），
    // 批准后才开始正常握手。
    if (m_requireApproval && !m_approved.contains(address)) {
        if (!m_pending.values().contains(address)) {
            const QString requestId = QStringLiteral("req-%1").arg(++m_requestSeq);
            m_pending.insert(requestId, address);
            emit joinRequestReceived(requestId, address);
        }
        socket->disconnectFromHost();
        return;
    }

    if (request.type == QByteArrayLiteral("c:ping")) {
        writeResponse(socket, ScaffoldingProtocol::kStatusOk, request.body);
        return;
    }
    if (request.type == QByteArrayLiteral("c:protocols")) {
        writeResponse(socket, ScaffoldingProtocol::kStatusOk,
                      QByteArrayLiteral("c:ping\0c:protocols\0c:server_port\0c:player_ping\0c:player_profiles_list"));
        return;
    }
    if (request.type == QByteArrayLiteral("c:server_port")) {
        if (m_serverPort == 0) {
            writeResponse(socket, ScaffoldingProtocol::kStatusServerNotReady, {});
        } else {
            QByteArray body(2, Qt::Uninitialized);
            body[0] = static_cast<char>((m_serverPort >> 8) & 0xFF);
            body[1] = static_cast<char>(m_serverPort & 0xFF);
            writeResponse(socket, ScaffoldingProtocol::kStatusOk, body);
        }
        return;
    }
    if (request.type == QByteArrayLiteral("c:player_ping")) {
        const QJsonObject json = QJsonDocument::fromJson(request.body).object();
        Peer peer;
        peer.name = json.value(QStringLiteral("name")).toString();
        peer.machineId = json.value(QStringLiteral("machine_id")).toString();
        if (!m_peers.contains(socket)) {
            m_peers.insert(socket, peer);
            emit peerJoined(address, peer.name);
        }
        writeResponse(socket, ScaffoldingProtocol::kStatusOk, {});
        return;
    }
    if (request.type == QByteArrayLiteral("c:player_profiles_list")) {
        QJsonArray players;
        QJsonObject host;
        host.insert(QStringLiteral("name"), QStringLiteral("host"));
        host.insert(QStringLiteral("machine_id"), QStringLiteral("host"));
        host.insert(QStringLiteral("vendor"), QStringLiteral("wtfml"));
        host.insert(QStringLiteral("kind"), QStringLiteral("HOST"));
        players.append(host);
        for (const Peer &peer : m_peers) {
            QJsonObject item;
            item.insert(QStringLiteral("name"), peer.name);
            item.insert(QStringLiteral("machine_id"), peer.machineId);
            item.insert(QStringLiteral("vendor"), QStringLiteral("wtfml"));
            item.insert(QStringLiteral("kind"), QStringLiteral("GUEST"));
            players.append(item);
        }
        writeResponse(socket, ScaffoldingProtocol::kStatusOk, QJsonDocument(players).toJson(QJsonDocument::Compact));
        return;
    }
    writeResponse(socket, 255, tr("未知的请求类型").toUtf8());
}

void ScaffoldingInfoServer::writeResponse(QTcpSocket *socket, quint8 status, const QByteArray &body) {
    socket->write(ScaffoldingProtocol::encodeResponse(status, body));
}

void ScaffoldingInfoServer::approve(const QString &requestId) {
    const QString address = m_pending.take(requestId);
    if (!address.isEmpty() && !m_approved.contains(address)) m_approved.append(address);
}

void ScaffoldingInfoServer::reject(const QString &requestId) { m_pending.remove(requestId); }

void ScaffoldingInfoServer::ban(const QString &peerAddress) {
    if (!m_banned.contains(peerAddress)) m_banned.append(peerAddress);
    m_approved.removeAll(peerAddress);
    for (QTcpSocket *socket : m_buffers.keys()) {
        if (peerKey(socket) == peerAddress) socket->disconnectFromHost();
    }
}

void ScaffoldingInfoServer::kick(const QString &peerAddress) {
    m_approved.removeAll(peerAddress);
    for (QTcpSocket *socket : m_buffers.keys()) {
        if (peerKey(socket) == peerAddress) socket->disconnectFromHost();
    }
}

void ScaffoldingInfoServer::onDisconnected() {
    auto *socket = qobject_cast<QTcpSocket *>(sender());
    if (socket == nullptr) return;
    const bool wasKnown = m_peers.contains(socket);
    const QString address = peerKey(socket);
    m_buffers.remove(socket);
    m_peers.remove(socket);
    if (wasKnown) emit peerLeft(address);
    socket->deleteLater();
}

// ---------------------------------------------------------------------------
// 房客端
// ---------------------------------------------------------------------------

ScaffoldingInfoClient::ScaffoldingInfoClient(QObject *parent) : QObject(parent) {
    m_retryTimer = new QTimer(this);
    m_retryTimer->setInterval(kPingIntervalMs);
    connect(m_retryTimer, &QTimer::timeout, this, &ScaffoldingInfoClient::pingTick);
    m_heartbeatTimer = new QTimer(this);
    m_heartbeatTimer->setInterval(kHeartbeatMs);
    connect(m_heartbeatTimer, &QTimer::timeout, this, [this] {
        QJsonObject ping;
        ping.insert(QStringLiteral("name"), m_playerName);
        ping.insert(QStringLiteral("machine_id"), m_machineId);
        ping.insert(QStringLiteral("vendor"), QStringLiteral("wtfml"));
        sendRequest(QByteArrayLiteral("c:player_ping"),
                    QJsonDocument(ping).toJson(QJsonDocument::Compact));
    });
}

ScaffoldingInfoClient::~ScaffoldingInfoClient() { stop(); }

bool ScaffoldingInfoClient::connectTo(const QString &host, quint16 port, const QString &playerName,
                                      const QString &machineId, QString *problem) {
    if (host.isEmpty() || port == 0) {
        if (problem) *problem = tr("房主地址或端口无效");
        return false;
    }
    m_host = host;
    m_port = port;
    m_playerName = playerName;
    m_machineId = machineId;
    m_serverPortGot = false;
    m_phase = 0;
    m_pingAttempts = 0;

    m_socket = new QTcpSocket(this);
    connect(m_socket, &QTcpSocket::connected, this, &ScaffoldingInfoClient::onConnected);
    connect(m_socket, &QTcpSocket::readyRead, this, &ScaffoldingInfoClient::onReadyRead);
    connect(m_socket, &QTcpSocket::errorOccurred, this, &ScaffoldingInfoClient::onError);
    m_socket->connectToHost(host, port);
    m_retryTimer->start();
    return true;
}

void ScaffoldingInfoClient::stop() {
    m_retryTimer->stop();
    m_heartbeatTimer->stop();
    if (m_socket) {
        m_socket->abort();
        m_socket->deleteLater();
        m_socket = nullptr;
    }
    m_buffer.clear();
}

bool ScaffoldingInfoClient::isConnected() const {
    return m_socket != nullptr && m_socket->state() == QAbstractSocket::ConnectedState;
}

void ScaffoldingInfoClient::onConnected() {
    // 断线重连后握手从头走，半截旧应答作废。
    m_phase = 0;
    m_buffer.clear();
    emit connected();
    // 标准流程第 3 步：连上就发一次 c:ping，不等定时器。
    sendRequest(QByteArrayLiteral("c:ping"), QByteArrayLiteral("wtfml"));
}

void ScaffoldingInfoClient::pingTick() {
    if (!isConnected()) {
        ++m_pingAttempts;
        if (m_pingAttempts > kMaxPingAttempts) {
            m_retryTimer->stop();
            emit failed(QStringLiteral("HANDSHAKE_TIMEOUT"), tr("连接房主超时，可能网络无法直连"));
            return;
        }
        m_socket->connectToHost(m_host, m_port);
        return;
    }
    if (m_serverPortGot) return;
    // 房主还没打开世界（状态 32）时停在 phase 2，每轮重新问端口；再发 ping 会把回显当成端口应答。
    if (m_phase == 2) sendRequest(QByteArrayLiteral("c:server_port"), {});
    else sendRequest(QByteArrayLiteral("c:ping"), QByteArrayLiteral("wtfml"));
}

void ScaffoldingInfoClient::sendRequest(const QByteArray &type, const QByteArray &body) {
    if (!isConnected()) return;
    m_socket->write(ScaffoldingProtocol::encodeRequest(type, body));
}

void ScaffoldingInfoClient::onReadyRead() {
    m_buffer.append(m_socket->readAll());
    quint8 status = 0;
    QByteArray body;
    while (ScaffoldingProtocol::takeResponse(m_buffer, &status, &body)) {
        if (m_serverPortGot) continue;  // 之后都是心跳回包
        if (m_phase == 0) {
            m_phase = 1;
            emit handshaken();
            sendRequest(QByteArrayLiteral("c:protocols"),
                        QByteArrayLiteral("c:ping\0c:protocols\0c:server_port\0c:player_ping"));
        } else if (m_phase == 1) {
            m_phase = 2;
            sendRequest(QByteArrayLiteral("c:server_port"), {});
        } else if (m_phase == 2) {
            if (status == ScaffoldingProtocol::kStatusOk && body.size() == 2) {
                m_serverPortGot = true;
                m_retryTimer->stop();
                const quint16 port = static_cast<quint16>((static_cast<quint8>(body.at(0)) << 8) |
                                                          static_cast<quint8>(body.at(1)));
                m_heartbeatTimer->start();
                emit serverPortResolved(port);
            } else if (status != ScaffoldingProtocol::kStatusServerNotReady) {
                emit failed(QStringLiteral("RELAY_UNREACHABLE"), tr("房主接口返回了错误状态"));
            }
        }
    }
}
void ScaffoldingInfoClient::onError() {
    if (m_serverPortGot) return;
    if (m_socket) m_socket->abort();
}

}  // namespace Network
