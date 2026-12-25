/**
 * @file NetworkManager.cpp
 * @brief 联机逻辑门面实现：Scaffolding 房间码、运行时、后端与联机信息协议。
 */

#include "NetworkManager.hpp"

#include "EasyTierBackend.hpp"
#include "MultiplayerConfig.hpp"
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
    m_defaultPeers = MultiplayerConfig{}.discoveryNodes();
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
    // 房客也要带发现节点：不给就始终找不到房主（两边至少要有同一个节点才能互相发现）。
    room.peers = m_defaultPeers;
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
                                                            const QString &roomId, QString *problem) {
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
    // 每个房间一个运行目录：同一台机器上开两份启动器（或一房主一房客）
    // 各写各的 easytier.toml，不会互相覆盖监听端口。
    const QString runDir = QDir(runtime.rootDir)
                               .filePath(QStringLiteral("run/") +
                                         (roomId.isEmpty() ? QStringLiteral("default")
                                                           : NetworkSecurityPolicy::sanitizedRoomId(roomId)));
    backend->configure(paths, runDir, options);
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
                publishSnapshot();
                if (m_guest) {
                    maybeConnectGuestInfo();
                    return;
                }
                // 需房主批准（无网卡）：新上线的节点先当成入房申请，按虚拟 IP 报给界面。
                if (m_accessMode == QStringLiteral("approval") && m_noTun) {
                    for (const PeerInfo &peer : snapshot.peers) {
                        if (peer.virtualIp.isEmpty()) continue;
                        if (m_approvedPeerIps.contains(peer.virtualIp) ||
                            m_bannedPeerIps.contains(peer.virtualIp) ||
                            m_requestedPeerIps.contains(peer.virtualIp)) continue;
                        m_requestedPeerIps.insert(peer.virtualIp);
                        emit joinRequestReceived(peer.virtualIp, peer.virtualIp);
                    }
                    // 引擎重启后节点表会短暂为空，网络就绪时才判断谁走了。
                    if (isOnlineState(snapshot.state)) {
                        for (const QString &ip : QSet<QString>(m_requestedPeerIps)) {
                            const bool present = std::any_of(
                                snapshot.peers.cbegin(), snapshot.peers.cend(),
                                [&ip](const PeerInfo &peer) { return peer.virtualIp == ip; });
                            if (present) continue;
                            m_requestedPeerIps.remove(ip);
                            if (!m_approvedPeerIps.contains(ip)) emit joinRequestExpired(ip);
                        }
                    }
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
    // 无网卡模式由 EasyTier ACL 按虚拟 IP 拦；信息服务器再按 TCP 来源地址拦会把所有人
    // 都当成 127.0.0.1（批一个等于批所有人）。有网卡模式沿用来源地址。
    server->setRequireApproval(m_accessMode == QStringLiteral("approval") && !m_noTun);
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

bool NetworkManager::ensureGuestForward(quint16 virtualPort, quint16 localPort, const QString &hostIp) {
    if (virtualPort == 0 || localPort == 0 || hostIp.isEmpty()) return false;
    if (m_guestForwardedPorts.contains(virtualPort)) return true;
    PortForwardRule rule;
    rule.proto = QStringLiteral("tcp");
    rule.bindAddr = QStringLiteral("127.0.0.1:%1").arg(localPort);
    rule.dstAddr = hostIp + QLatin1Char(':') + QString::number(virtualPort);
    m_portForwards.append(rule);
    m_guestForwardedPorts.insert(virtualPort);
    return true;
}

bool NetworkManager::applyPortForwardNow() {
    if (!m_backend || m_portForwards.isEmpty()) return false;
    return m_backend->addPortForward(m_portForwards.last());
}

void NetworkManager::maybeConnectGuestInfo() {
    if (m_infoClient != nullptr || !m_guest) return;
    if (!m_snapshot.networkReady) return;
    // 无网卡模式（产品默认）下，房客没有虚拟网卡：到房主虚拟 IP 的直连 TCP 不通，
    // 联机信息端口也得先经 --port-forward 转发到本机回环，再从回环地址连。
    const bool needForward = m_noTun;
    for (const PeerInfo &peer : m_snapshot.peers) {
        quint16 centerPort = 0;
        if (!ScaffoldingCode::centerPortFromHostname(peer.hostname, &centerPort)) continue;
        if (peer.virtualIp.isEmpty()) continue;
        if (needForward && !m_guestForwardedPorts.contains(centerPort)) {
            // 先把信息端口转发到本机回环，再重启一次引擎让规则生效；之后同一轮会再进来。
            if (m_guestLocalCenterPort == 0) {
                static const quint16 kBase = 25680;
                for (quint16 candidate = kBase; candidate < kBase + 200; ++candidate) {
                    QTcpServer probe;
                    if (probe.listen(QHostAddress::LocalHost, candidate)) {
                        m_guestLocalCenterPort = candidate;
                        probe.close();
                        break;
                    }
                }
            }
            if (m_guestLocalCenterPort == 0) {
                emit logLine(QCoreApplication::translate("Network", "联机信息端口没有可用的本机回环端口"));
                return;
            }
            if (ensureGuestForward(centerPort, m_guestLocalCenterPort, peer.virtualIp)) {
                if (applyPortForwardNow()) {
                    // 热加成功：不用重启，直接继续连联机信息端口。
                } else if (restart(nullptr) && m_infoClient == nullptr) {
                    return;  // 不支持热加，重启后这次连接作废，下一帧快照再进来（已转发则不再重启）
                }
            }
        }
        const QString connectHost = needForward ? QStringLiteral("127.0.0.1") : peer.virtualIp;
        const quint16 connectPort = needForward ? m_guestLocalCenterPort : centerPort;
        auto *client = new ScaffoldingInfoClient(this);
        connect(client, &ScaffoldingInfoClient::serverPortResolved, this, [this, peer](quint16 port) {
            m_serverPort = port;
            m_hostVirtualAddress = peer.virtualIp + QLatin1Char(':') + QString::number(port);
            emit joinAddressChanged(m_hostVirtualAddress);
            emit guestHostResolved(peer.virtualIp, port);
        });
        connect(client, &ScaffoldingInfoClient::handshaken, this, &NetworkManager::guestHostConnected);
        connect(client, &ScaffoldingInfoClient::failed, this,
                [this](const QString &code, const QString &detail) {
                    emit logLine(QCoreApplication::translate("Network", "联机信息接口失败：%1 %2").arg(code, detail));
                    // 失败不能只写日志：界面会一直停在「正在加入」。
                    // 找不到房主与找到但直连失败分开报（界面按错误码给不同建议）。
                    const bool noHost = code == QLatin1String("HANDSHAKE_TIMEOUT");
                    emit failed(noHost
                                    ? QCoreApplication::translate("Network", "连接房主超时，找不到房主或双方无法直连：%1").arg(detail)
                                    : QCoreApplication::translate("Network", "联机信息接口失败：%1").arg(detail));
                });
        QString problem;
        if (client->connectTo(connectHost, connectPort, m_playerName, ScaffoldingProtocol::localMachineId(),
                              &problem)) {
            m_infoClient = client;
        } else {
            client->deleteLater();
        }
        return;
    }
}

void NetworkManager::respondJoinRequest(const QString &requestId, bool approve) {
    if (m_accessMode == QStringLiteral("approval") && m_noTun && !m_guest) {
        // requestId 就是申请者的虚拟 IP（见 snapshotChanged 那一支）。
        if (approve) {
            if (!m_approvedPeerIps.contains(requestId)) m_approvedPeerIps.append(requestId);
        }
        if (!approve) return;
        if (m_backend != nullptr && running()) {
            m_restarting = true;
            restart(nullptr);
            m_restarting = false;
        }
        return;
    }
    if (m_infoServer == nullptr) return;
    if (approve) m_infoServer->approve(requestId);
    else m_infoServer->reject(requestId);
}

bool NetworkManager::isAdmitted(const QString &virtualIp) const {
    if (m_accessMode != QStringLiteral("approval") || !m_noTun || m_guest) return true;
    return m_approvedPeerIps.contains(virtualIp);
}

void NetworkManager::kickPeer(const QString &virtualIp) {
    if (m_accessMode == QStringLiteral("approval") && m_noTun && !m_guest) {
        m_approvedPeerIps.removeAll(virtualIp);
        m_requestedPeerIps.remove(virtualIp);
        if (m_backend != nullptr && running()) {
            m_restarting = true;
            restart(nullptr);
            m_restarting = false;
        }
        return;
    }
    if (m_infoServer != nullptr) m_infoServer->kick(virtualIp);
}

void NetworkManager::banPeer(const QString &virtualIp) {
    if (m_accessMode == QStringLiteral("approval") && m_noTun && !m_guest) {
        m_approvedPeerIps.removeAll(virtualIp);
        m_requestedPeerIps.remove(virtualIp);
        if (!m_bannedPeerIps.contains(virtualIp)) m_bannedPeerIps.append(virtualIp);
        if (m_backend != nullptr && running()) {
            m_restarting = true;
            restart(nullptr);
            m_restarting = false;
        }
        return;
    }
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
    std::unique_ptr<NetworkBackend> backend = makeBackend(runtime, room.roomId, problem);
    if (!backend) return false;

    const bool sameRoomRestart = m_activeRoomId == room.roomId && !m_guest;
    m_backend = std::move(backend);
    m_runtimeVersion = runtime.version;
    m_activeRoomId = room.roomId;
    m_guest = room.guest;
    m_accessMode = room.accessMode.isEmpty() ? m_accessMode : room.accessMode;
    // 先 setServerPort() 再 start() 的调用方（服务端联动、测试）已经把端口给了，
    // 不能用房间表里的旧值盖掉它；房间表里有值且当前为空时才取。
    if (m_serverPort == 0) m_serverPort = room.serverPort;
    m_hostVirtualAddress.clear();
    // 房主重启（批准/踢出/拉黑/换邀请码会重启引擎）沿用原来的联机信息端口与审批名单：
    // 换端口的话房客手里的端口转发与信息连接都指向旧端口；清名单等于刚批准的人又被拒。
    if (m_guest) m_centerPort = 0;
    if (!m_guest && !sameRoomRestart) {
        m_approvedPeerIps.clear();
        m_bannedPeerIps.clear();
        m_requestedPeerIps.clear();
    }
    if (!m_guest && m_centerPort == 0) {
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
    if (!m_guest) {
        config.staticIpv4 = QStringLiteral("10.144.0.1/24");
        // 同机冒烟/调试：房主的固定监听端口（WTFML_ET_LISTEN_PORT），重启后也沿用。
        const QString forced = qEnvironmentVariable("WTFML_ET_LISTEN_PORT");
        if (!forced.isEmpty()) config.listenPort = forced.toUShort();
    }
    // 需房主批准 + 无网卡：按虚拟 IP 在文件层拦截（见 RoomConfig::enforceAllowedSources）。
    if (!m_guest && m_accessMode == QStringLiteral("approval") && m_noTun) {
        config.enforceAllowedSources = true;
        config.allowedSourceIps = m_approvedPeerIps;
    }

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
    m_restarting = true;
    emit stateChanged(RoomState::Stopped);
    const bool ok = start(m_activeRoomId, problem);
    m_restarting = false;
    return ok;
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
    m_guestForwardedPorts.clear();
    m_portForwards.clear();
    m_guestLocalCenterPort = 0;
    m_guestLocalGamePort = 0;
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
