/**
 * @file NetworkManager.cpp
 * @brief 联机逻辑门面实现：Scaffolding 房间码、运行时、后端与联机信息协议。
 */

#include "NetworkManager.hpp"

#include "EasyTierBackend.hpp"
#include "NetworkServerBridge.hpp"
#include "NetworkSecurityPolicy.hpp"
#include "ScaffoldingCode.hpp"
#include "ScaffoldingProtocol.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QHostAddress>
#include <QRandomGenerator>
#include <QTcpServer>

#include <algorithm>

namespace Network {
namespace {

QString randomHex(int bytes) {
    QByteArray raw(bytes, Qt::Uninitialized);
    auto *generator = QRandomGenerator::system();
    for (int i = 0; i < bytes; ++i) raw[i] = static_cast<char>(generator->bounded(256));
    return QString::fromLatin1(raw.toHex());
}

quint16 pickAnyPort(QString *problem) {
    QTcpServer probe;
    if (!probe.listen(QHostAddress::Any, 0)) {
        if (problem) *problem = QCoreApplication::translate("Network", "本机没有可用的联机信息端口");
        return 0;
    }
    const quint16 port = probe.serverPort();
    probe.close();
    return port;
}

}  // namespace

NetworkManager::NetworkManager(QString roomStoreRoot, QString runtimeRoot, QObject *parent)
    : QObject(parent),
      m_store(std::move(roomStoreRoot)),
      m_runtime(std::move(runtimeRoot)) {
    m_snapshot.engine = EngineKind::EasyTier;
}

NetworkManager::~NetworkManager() { stop(); }

void NetworkManager::setEngineConfig(const NetworkEngineConfig &config) { m_engine = config; }

void NetworkManager::setBackendFactory(BackendFactory factory) { m_factory = std::move(factory); }

void NetworkManager::setDefaultPeers(const QStringList &peers) { m_defaultPeers = peers; }

void NetworkManager::setPolicy(const PolicyOptions &policy) { m_policy = policy; }

void NetworkManager::setAccessMode(const QString &mode) {
    if (mode == QStringLiteral("approval")) {
        m_accessMode = mode;
    } else {
        m_accessMode = QStringLiteral("code");
    }
}

void NetworkManager::setServerPort(quint16 port) {
    m_serverPort = port;
    if (m_infoServer != nullptr) m_infoServer->setServerPort(port);
    if (!m_guest && !m_hostVirtualAddress.isEmpty()) {
        const QString address = NetworkServerBridge::joinAddress(m_hostVirtualAddress, port);
        if (!address.isEmpty()) emit joinAddressChanged(address);
    }
}

bool NetworkManager::load(QString *problem) {
    m_loaded = m_store.load(problem);
    emit roomsChanged();
    emit historyChanged();
    return m_loaded;
}

RoomRecord NetworkManager::createRoom(const QString &displayName, int maxPeers, bool p2pOnly,
                                      QString *problem) {
    if (problem) problem->clear();
    const QString name = displayName.trimmed();
    if (name.isEmpty()) {
        if (problem) *problem = QCoreApplication::translate("Network", "房主名不能为空");
        return {};
    }
    QString codeProblem;
    const QString code = ScaffoldingCode::generate(&codeProblem);
    const ScaffoldingRoom parsed = ScaffoldingCode::parse(code, &codeProblem);
    if (parsed.code.isEmpty()) {
        if (problem) *problem = codeProblem;
        return {};
    }
    RoomRecord room;
    room.roomId = QStringLiteral("room-") + randomHex(4);
    room.displayName = name;
    room.networkName = parsed.networkName;
    room.networkSecret = parsed.networkSecret;
    room.inviteCode = parsed.code;
    room.accessMode = m_accessMode;
    room.peers = m_defaultPeers;
    room.maxPeers = maxPeers;
    room.p2pOnly = p2pOnly;
    room.guest = false;
    room.createdAt = QDateTime::currentDateTimeUtc();
    if (!m_store.upsertRoom(room, problem)) return {};
    m_guest = false;
    emit roomsChanged();
    return room;
}

QString NetworkManager::createInvite(const QString &roomId, int ttlMinutes, QString *problem) {
    Q_UNUSED(ttlMinutes);  // Scaffolding 房间码没有有效期
    if (problem) problem->clear();
    RoomRecord target = m_store.room(roomId);
    if (target.roomId.isEmpty() || target.revoked) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间不存在或已撤销：%1").arg(roomId);
        return {};
    }
    if (target.guest) {
        if (problem) *problem = QCoreApplication::translate("Network", "加入方不能创建房间邀请码");
        return {};
    }
    if (target.inviteCode.isEmpty()) {
        const QString code = ScaffoldingCode::generate(problem);
        if (code.isEmpty()) return {};
        const ScaffoldingRoom parsed = ScaffoldingCode::parse(code, problem);
        if (parsed.code.isEmpty()) return {};
        target.networkName = parsed.networkName;
        target.networkSecret = parsed.networkSecret;
        target.inviteCode = parsed.code;
        if (!m_store.upsertRoom(target, problem)) return {};
    }
    return target.inviteCode;
}

QString NetworkManager::resetInvite(const QString &roomId, QString *problem) {
    if (problem) problem->clear();
    RoomRecord target = m_store.room(roomId);
    if (target.roomId.isEmpty() || target.revoked || target.guest) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间不存在或不能重置：%1").arg(roomId);
        return {};
    }
    const QString code = ScaffoldingCode::generate(problem);
    if (code.isEmpty()) return {};
    const ScaffoldingRoom parsed = ScaffoldingCode::parse(code, problem);
    if (parsed.code.isEmpty()) return {};
    target.networkName = parsed.networkName;
    target.networkSecret = parsed.networkSecret;
    target.inviteCode = parsed.code;
    if (!m_store.upsertRoom(target, problem)) return {};
    emit roomsChanged();
    return target.inviteCode;
}

QString NetworkManager::inviteCodeFor(const QString &roomId) const { return m_store.room(roomId).inviteCode; }

bool NetworkManager::revokeInvite(const QString &code, QString *problem) {
    return m_store.revokeInvite(code, problem);
}

RoomRecord NetworkManager::joinByInvite(const QString &code, QString *problem) {
    if (problem) problem->clear();
    const ScaffoldingRoom parsed = ScaffoldingCode::parse(code, problem);
    if (parsed.code.isEmpty()) return {};
    RoomRecord room;
    room.roomId = QStringLiteral("room-") + parsed.code.mid(2).remove(QLatin1Char('-')).right(8);
    room.displayName = QCoreApplication::translate("Network", "房主");
    room.networkName = parsed.networkName;
    room.networkSecret = parsed.networkSecret;
    room.inviteCode = parsed.code;
    room.guest = true;
    room.maxPeers = 8;
    room.p2pOnly = true;
    room.createdAt = QDateTime::currentDateTimeUtc();
    if (!m_store.upsertRoom(room, problem)) return {};
    m_guest = true;
    m_guestRoomId = room.roomId;
    m_serverPort = 0;
    m_hostVirtualAddress.clear();
    emit roomsChanged();
    return room;
}

QList<RoomRecord> NetworkManager::rooms() const { return m_store.rooms(); }

RoomRecord NetworkManager::room(const QString &roomId) const { return m_store.room(roomId); }

QList<RoomHistoryEntry> NetworkManager::history(int limit) const { return m_store.history(limit); }

std::unique_ptr<NetworkBackend> NetworkManager::makeBackend(const InstalledRuntime &runtime,
                                                            QString *problem) {
    if (m_factory) {
        auto backend = m_factory();
        if (!backend && problem) *problem = QCoreApplication::translate("Network", "没有可用的联机后端");
        return backend;
    }
    if (runtime.coreBinary.isEmpty()) {
        if (problem) *problem = QCoreApplication::translate("Network", "联机运行时还没有安装");
        return {};
    }
    auto backend = std::make_unique<EasyTierBackend>();
    EasyTierPaths paths;
    paths.coreBinary = m_engine.coreBinary.isEmpty() ? runtime.coreBinary : m_engine.coreBinary;
    paths.cliBinary = m_engine.cliBinary.isEmpty() ? runtime.cliBinary : m_engine.cliBinary;
    EasyTierOptions options;
    options.policy = m_policy;
    options.startTimeoutMs = m_engine.startTimeoutMs;
    options.rpcTimeoutMs = m_engine.rpcTimeoutMs;
    options.stopTimeoutMs = m_engine.stopTimeoutMs;
    backend->configure(paths, QDir(runtime.rootDir).filePath(QStringLiteral("run")), options);
    return backend;
}

void NetworkManager::bindBackend() {
    connect(m_backend.get(), &NetworkBackend::stateChanged, this, [this](RoomState state) {
        m_snapshot.state = state;
        publishSnapshot();
        emit stateChanged(state);
    });
    connect(m_backend.get(), &NetworkBackend::snapshotChanged, this,
            [this](const NetworkSnapshot &snapshot) {
                m_snapshot = snapshot;
                if (m_guest) {
                    maybeConnectGuestInfo();
                    return;
                }
                if (snapshot.localVirtualIp.isEmpty()) return;
                const QString address =
                    NetworkServerBridge::joinAddress(snapshot.localVirtualIp, m_serverPort);
                if (address != m_hostVirtualAddress) {
                    m_hostVirtualAddress = address;
                    emit joinAddressChanged(address);
                }
            });
    connect(m_backend.get(), &NetworkBackend::logLine, this, &NetworkManager::logLine);
    connect(m_backend.get(), &NetworkBackend::failed, this, &NetworkManager::failed);
}

void NetworkManager::startHostInfoServer(quint16 centerPort) {
    if (m_infoServer != nullptr) stopInfoServer();
    auto *server = new ScaffoldingInfoServer(this);
    QString problem;
    if (!server->start(QStringLiteral("0.0.0.0"), centerPort, &problem)) {
        server->deleteLater();
        emit failed(problem);
        return;
    }
    server->setRequireApproval(m_accessMode == QStringLiteral("approval"));
    server->setServerPort(m_serverPort);
    connect(server, &ScaffoldingInfoServer::joinRequestReceived, this,
            [this](const QString &requestId, const QString &virtualIp) {
                emit joinRequestReceived(requestId, virtualIp);
            });
    connect(server, &ScaffoldingInfoServer::peerJoined, this,
            [this](const QString &address, const QString &name) {
                emit logLine(QCoreApplication::translate("Network", "成员加入：%1（%2）").arg(name, address));
            });
    m_infoServer = server;
}

void NetworkManager::stopInfoServer() {
    if (m_infoServer != nullptr) {
        m_infoServer->stop();
        m_infoServer->deleteLater();
        m_infoServer = nullptr;
    }
}

void NetworkManager::maybeConnectGuestInfo() {
    if (m_infoClient != nullptr || !m_guest) return;
    if (!m_snapshot.networkReady) return;
    for (const PeerInfo &peer : m_snapshot.peers) {
        quint16 centerPort = 0;
        if (!ScaffoldingCode::centerPortFromHostname(peer.hostname, &centerPort)) continue;
        if (peer.virtualIp.isEmpty()) continue;
        auto *client = new ScaffoldingInfoClient(this);
        connect(client, &ScaffoldingInfoClient::serverPortResolved, this, [this, peer](quint16 port) {
            m_serverPort = port;
            m_hostVirtualAddress = peer.virtualIp + QLatin1Char(':') + QString::number(port);
            emit joinAddressChanged(m_hostVirtualAddress);
            emit guestHostResolved(peer.virtualIp, port);
        });
        connect(client, &ScaffoldingInfoClient::failed, this,
                [this](const QString &code, const QString &detail) {
                    emit logLine(QCoreApplication::translate("Network", "联机信息接口失败：%1 %2").arg(code, detail));
                });
        QString problem;
        if (client->connectTo(peer.virtualIp, centerPort, QStringLiteral("guest"), QStringLiteral("wtfml"),
                              &problem)) {
            m_infoClient = client;
        } else {
            client->deleteLater();
        }
        return;
    }
}

void NetworkManager::respondJoinRequest(const QString &requestId, bool approve) {
    if (m_infoServer == nullptr) return;
    if (approve) m_infoServer->approve(requestId);
    else m_infoServer->reject(requestId);
}

void NetworkManager::kickPeer(const QString &virtualIp) {
    if (m_infoServer != nullptr) m_infoServer->kick(virtualIp);
}

void NetworkManager::banPeer(const QString &virtualIp) {
    if (m_infoServer != nullptr) m_infoServer->ban(virtualIp);
}

bool NetworkManager::start(const QString &roomId, QString *problem) {
    if (problem) problem->clear();
    if (running()) {
        if (problem) *problem = QCoreApplication::translate("Network", "已经有一个房间在运行");
        return false;
    }
    const RoomRecord room = m_store.room(roomId);
    if (room.roomId.isEmpty() || room.revoked) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间不存在或已撤销：%1").arg(roomId);
        return false;
    }
    QString runtimeProblem;
    const InstalledRuntime runtime = m_runtime.current(&runtimeProblem);
    if (!runtime.valid) {
        if (problem) *problem = runtimeProblem.isEmpty()
                                    ? QCoreApplication::translate("Network", "联机运行时还没有安装")
                                    : runtimeProblem;
        return false;
    }
    std::unique_ptr<NetworkBackend> backend = makeBackend(runtime, problem);
    if (!backend) return false;

    m_backend = std::move(backend);
    m_runtimeVersion = runtime.version;
    m_activeRoomId = room.roomId;
    m_guest = room.guest;
    m_accessMode = room.accessMode.isEmpty() ? m_accessMode : room.accessMode;
    m_serverPort = room.serverPort;
    m_hostVirtualAddress.clear();
    m_centerPort = 0;
    if (!m_guest) {
        m_centerPort = pickAnyPort(problem);
        if (m_centerPort == 0) {
            m_backend.reset();
            return false;
        }
    }
    bindBackend();

    RoomConfig config;
    config.roomId = room.roomId;
    config.displayName = room.displayName;
    config.networkName = room.networkName;
    config.networkSecret = room.networkSecret;
    config.peers = room.peers;
    config.maxPeers = room.maxPeers;
    config.p2pOnly = room.p2pOnly;
    config.centerPort = m_centerPort;
    config.noTun = m_noTun;
    config.portForwards = m_portForwards;

    if (!m_backend->start(config, problem)) {
        m_backend.reset();
        m_activeRoomId.clear();
        m_runtimeVersion.clear();
        return false;
    }
    if (!m_guest) startHostInfoServer(m_centerPort);
    m_startedAt = QDateTime::currentDateTimeUtc();
    RoomRecord updated = room;
    updated.lastUsedAt = m_startedAt;
    m_store.upsertRoom(updated, nullptr);
    m_snapshot.state = RoomState::Starting;
    publishSnapshot();
    return true;
}

bool NetworkManager::restart(QString *problem) {
    if (!m_backend || m_activeRoomId.isEmpty()) {
        if (problem) *problem = QCoreApplication::translate("Network", "当前没有正在运行的房间");
        return false;
    }
    m_backend->stop();
    m_backend.reset();
    if (m_infoClient != nullptr) {
        m_infoClient->stop();
        m_infoClient->deleteLater();
        m_infoClient = nullptr;
    }
    m_snapshot = NetworkSnapshot{};
    m_snapshot.engine = EngineKind::EasyTier;
    emit stateChanged(RoomState::Stopped);
    return start(m_activeRoomId, problem);
}

void NetworkManager::stop() {
    stopInfoServer();
    if (m_infoClient != nullptr) {
        m_infoClient->stop();
        m_infoClient->deleteLater();
        m_infoClient = nullptr;
    }
    if (!m_backend) return;
    const RoomState finalState = m_snapshot.state;
    const bool relayed = m_snapshot.relayActive;
    const int peers = m_snapshot.onlinePeers;
    m_backend->stop();
    m_backend.reset();

    const QString roomId = m_activeRoomId;
    m_activeRoomId.clear();
    m_runtimeVersion.clear();
    m_hostVirtualAddress.clear();
    m_guest = false;
    m_guestRoomId.clear();
    m_serverPort = 0;
    m_centerPort = 0;
    m_snapshot = NetworkSnapshot{};
    m_snapshot.engine = EngineKind::EasyTier;
    emit stateChanged(RoomState::Stopped);
    emit snapshotChanged(m_snapshot);

    if (!roomId.isEmpty() && m_startedAt.isValid()) {
        RoomHistoryEntry entry;
        entry.roomId = roomId;
        entry.startedAt = m_startedAt;
        entry.endedAt = QDateTime::currentDateTimeUtc();
        entry.peerCount = peers;
        entry.result = finalState == RoomState::Failed ? QStringLiteral("failed")
                       : relayed                      ? QStringLiteral("relayed")
                                                      : QStringLiteral("stopped");
        m_store.appendHistory(entry);
        m_store.save(nullptr);
        emit historyChanged();
    }
    m_startedAt = QDateTime();
}

bool NetworkManager::running() const {
    return m_backend != nullptr && m_backend->processRunning();
}

QString NetworkManager::joinAddress() const {
    if (m_guest) return m_hostVirtualAddress;
    if (m_snapshot.localVirtualIp.isEmpty() || m_serverPort == 0) return {};
    return NetworkServerBridge::joinAddress(m_snapshot.localVirtualIp, m_serverPort);
}

void NetworkManager::publishSnapshot() { emit snapshotChanged(m_snapshot); }

}  // namespace Network
