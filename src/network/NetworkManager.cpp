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

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QHostAddress>
#include <QRandomGenerator>
#include <QThread>
#include <QTimer>

#include <utility>

namespace Network {
namespace {

QString randomHex(int bytes) {
    QByteArray raw(bytes, Qt::Uninitialized);
    auto *generator = QRandomGenerator::system();
    for (int i = 0; i < bytes; ++i) raw[i] = static_cast<char>(generator->bounded(256));
    return QString::fromLatin1(raw.toHex());
}

/// 结束房间后引擎多留的时间：关房通知和断开连接要经它送到对方。
constexpr int kFarewellMs = 1000;
constexpr int kExitFarewellMs = 300;

/// 房客刚启动时会先用引擎的默认网段，稍后才换成房间网段；换之前连过去，房主那边认不出是谁。
bool sameSubnet(const QString &left, const QString &right) {
    constexpr quint32 mask = 0xFFFFFF00;
    const quint32 a = QHostAddress(left).toIPv4Address();
    return a != 0 && (a & mask) == (QHostAddress(right).toIPv4Address() & mask);
}

}  // namespace

NetworkManager::NetworkManager(QString roomStoreRoot, QString runtimeRoot, QObject *parent)
    : QObject(parent),
      m_store(std::move(roomStoreRoot)),
      m_runtime(std::move(runtimeRoot)) {
    m_snapshot.engine = EngineKind::EasyTier;
    m_defaultPeers = MultiplayerConfig{}.discoveryNodes();
}

NetworkManager::~NetworkManager() {
    stop();
    // 启动器正在退出，事件循环没有了：告别已经交给系统，等引擎把它送出去。
    if (!m_retired.empty()) QThread::msleep(kExitFarewellMs);
}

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
    if (m_infoServer) m_infoServer->setServerPort(port);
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
    if (!m_loaded && !load(problem)) return {};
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
    if (!m_loaded && !load(problem)) return {};
    RoomRecord room;
    // 房间码后八位就是密钥，运行目录、历史和日志都不能使用它作为标识。
    for (const RoomRecord &existing : m_store.rooms()) {
        if (existing.guest && existing.inviteCode == parsed.code) {
            room = existing;
            break;
        }
    }
    if (room.roomId.isEmpty()) room.roomId = QStringLiteral("guest-") + randomHex(16);
    room.displayName = QCoreApplication::translate("Network", "房主");
    room.networkName = parsed.networkName;
    room.networkSecret = parsed.networkSecret;
    room.inviteCode = parsed.code;
    room.guest = true;
    room.maxPeers = 8;
    room.p2pOnly = true;
    // 房客也要带发现节点：不给就始终找不到房主（两边至少要有同一个节点才能互相发现）。
    room.peers = m_defaultPeers;
    if (!room.createdAt.isValid()) room.createdAt = QDateTime::currentDateTimeUtc();
    if (!m_store.upsertRoom(room, problem)) return {};
    m_guest = true;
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
        if (!backend && problem) *problem = QCoreApplication::translate("Network", "联机组件不可用");
        return backend;
    }
    if (runtime.coreBinary.isEmpty()) {
        if (problem) *problem = QCoreApplication::translate("Network", "联机组件未安装");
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
                if (m_infoServer) {
                    QHash<QString, QString> nodes;
                    for (const PeerInfo &peer : snapshot.peers) {
                        if (!peer.virtualIp.isEmpty()) nodes.insert(peer.virtualIp, peer.peerId);
                    }
                    m_infoServer->noteNodes(nodes);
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

bool NetworkManager::startHostInfoServer(const RoomRecord &room, QString *problem) {
    auto server = std::make_unique<ScaffoldingInfoServer>();
    // 无网卡模式下房客的连接由引擎转成本机回环连接，只听 127.0.0.1，不对局域网开放。
    if (!server->start(m_noTun ? QStringLiteral("127.0.0.1") : QStringLiteral("0.0.0.0"), problem)) return false;
    server->setRequireApproval(m_accessMode == QStringLiteral("approval"));
    server->setMaxGuests(room.maxPeers > 1 ? room.maxPeers - 1 : 0);
    server->setServerPort(m_serverPort);
    server->setRoom(m_sharedRoom);
    if (m_noTun) {
        server->setSourceLookup([this](quint16 port, std::function<void(bool, const QStringList &)> done) {
            if (!m_backend) {
                done(false, {});
                return;
            }
            m_backend->inboundSources(port, std::move(done));
        });
    }
    connect(server.get(), &ScaffoldingInfoServer::joinRequestReceived, this, &NetworkManager::joinRequestReceived);
    connect(server.get(), &ScaffoldingInfoServer::joinRequestExpired, this, &NetworkManager::joinRequestExpired);
    connect(server.get(), &ScaffoldingInfoServer::membersChanged, this, &NetworkManager::guestsChanged);
    connect(server.get(), &ScaffoldingInfoServer::logLine, this, &NetworkManager::logLine);
    m_infoServer = std::move(server);
    return true;
}

void NetworkManager::stopInfoClient() {
    m_guestInfoPending = false;
    m_guestLocalIp.clear();
    if (m_infoClient == nullptr) return;
    m_infoClient->disconnect(this);
    m_infoClient->stop();
    m_infoClient->deleteLater();
    m_infoClient = nullptr;
}

void NetworkManager::maybeConnectGuestInfo() {
    if (!m_backend || m_guestInfoPending) return;
    if (m_infoClient != nullptr) {
        if (!m_snapshot.localVirtualIp.isEmpty() && m_snapshot.localVirtualIp != m_guestLocalIp) {
            m_guestLocalIp = m_snapshot.localVirtualIp;
            m_infoClient->retryNow();
        }
        return;
    }
    for (const PeerInfo &peer : std::as_const(m_snapshot.peers)) {
        quint16 centerPort = 0;
        if (!ScaffoldingCode::centerPortFromHostname(peer.hostname, &centerPort)) continue;
        if (!sameSubnet(m_snapshot.localVirtualIp, peer.virtualIp)) continue;
        // 只走直连：还没打通就拨号，这条连接会卡在引擎里，打通之后也要很久才恢复。
        if (peer.state != PeerState::P2p) continue;
        m_guestInfoPending = true;
        const QString hostIp = peer.virtualIp;
        if (m_gameLocalPort != 0 && m_gameRule.bindAddr.isEmpty() && !openGamePort(m_gameLocalPort)) {
            m_gameLocalPort = 0;
        }
        const quint16 forwardPort = m_gameLocalPort != 0 ? NetworkSecurityPolicy::pickLoopbackPort() : 0;
        PortForwardRule game;
        game.bindAddr = QStringLiteral("127.0.0.1:%1").arg(forwardPort);
        game.dstAddr = hostIp + QLatin1Char(':') + QString::number(centerPort + 1);
        if (forwardPort == 0 || centerPort == 65535 || !m_gameRule.bindAddr.isEmpty()) {
            addGuestInfoForward(hostIp, centerPort);
            return;
        }
        // 先建游戏转发再建信息口转发：反过来的话，加第二条会把刚连上的信息连接断掉。房主是陶瓦时
        // 这一条猜不中，拿到端口后由 mapGamePort 换掉。
        const NetworkBackend *backend = m_backend.get();
        m_backend->addPortForward(game, [this, backend, game, forwardPort, hostIp, centerPort](bool ok,
                                                                                          const QString &reason) {
            if (backend != m_backend.get() || !m_guestInfoPending) return;  // 引擎已重启或已停
            if (ok) {
                m_gameRule = game;
                m_gamePort->setTarget(forwardPort);
            } else {
                // 先连房主，拿到端口后 mapGamePort 换一个回环端口重加。
                emit logLine(QCoreApplication::translate("Network", "游戏端口转发失败：%1").arg(reason));
            }
            addGuestInfoForward(hostIp, centerPort);
        });
        return;
    }
}

void NetworkManager::addGuestInfoForward(const QString &hostIp, quint16 centerPort) {
    // 无网卡模式下系统没有到虚拟网段的路由：先把房主的联机信息口转到本机回环，再连回环。
    QString problem;
    const quint16 localPort = NetworkSecurityPolicy::pickLoopbackPort(&problem);
    if (localPort == 0) {
        m_guestInfoPending = false;
        emit logLine(problem);
        return;
    }
    PortForwardRule rule;
    rule.bindAddr = QStringLiteral("127.0.0.1:%1").arg(localPort);
    rule.dstAddr = hostIp + QLatin1Char(':') + QString::number(centerPort);
    const NetworkBackend *backend = m_backend.get();
    m_backend->addPortForward(rule, [this, backend, hostIp, localPort](bool ok, const QString &reason) {
        if (backend != m_backend.get() || !m_guestInfoPending) return;
        m_guestInfoPending = false;
        if (ok) {
            connectGuestInfo(hostIp, localPort);
            return;
        }
        // 下一次快照再试，换一个本机端口。
        emit logLine(QCoreApplication::translate("Network", "联机信息端口转发失败：%1").arg(reason));
    });
}

void NetworkManager::connectGuestInfo(const QString &hostIp, quint16 localPort) {
    m_guestLocalIp = m_snapshot.localVirtualIp;
    m_infoClient = new ScaffoldingInfoClient(this);
    connect(m_infoClient, &ScaffoldingInfoClient::accessChanged, this, &NetworkManager::guestAccessChanged);
    connect(m_infoClient, &ScaffoldingInfoClient::roomReceived, this, &NetworkManager::guestRoomReceived);
    connect(m_infoClient, &ScaffoldingInfoClient::lost, this, &NetworkManager::guestHostLost);
    connect(m_infoClient, &ScaffoldingInfoClient::serverPortResolved, this, [this, hostIp](quint16 port) {
        m_serverPort = port;
        m_hostVirtualAddress = hostIp + QLatin1Char(':') + QString::number(port);
        emit joinAddressChanged(m_hostVirtualAddress);
        emit guestHostResolved(hostIp, port);
    });
    m_infoClient->connectTo(QStringLiteral("127.0.0.1"), localPort, m_playerName,
                            ScaffoldingProtocol::localMachineId(m_roomScope));
}

void NetworkManager::retryGuestInfo() {
    if (m_infoClient != nullptr) m_infoClient->retryNow();
}

void NetworkManager::mapGamePort(const QString &hostIp, quint16 hostPort, quint16 localPort,
                                 std::function<void(bool ok, const QString &problem)> done) {
    if (!m_backend) {
        done(false, QCoreApplication::translate("Network", "当前没有正在运行的房间"));
        return;
    }
    QString reason;
    if (!openGamePort(localPort, &reason)) {
        done(false, reason);
        return;
    }
    PortForwardRule rule;
    rule.dstAddr = hostIp + QLatin1Char(':') + QString::number(hostPort);
    if (m_gameRule.dstAddr == rule.dstAddr) {
        done(true, {});
        return;
    }
    // shortcut: 这个回环端口刚挑好就被占走时，上层会连游戏端口一起换；实际撞上过再在这里单独重挑。
    const quint16 forwardPort = NetworkSecurityPolicy::pickLoopbackPort(&reason);
    if (forwardPort == 0) {
        done(false, reason);
        return;
    }
    rule.bindAddr = QStringLiteral("127.0.0.1:%1").arg(forwardPort);
    const NetworkBackend *backend = m_backend.get();
    const auto add = [this, backend, rule, forwardPort, done] {
        if (backend != m_backend.get()) return;  // 引擎已重启或已停，重新握手后会再来
        m_backend->addPortForward(rule, [this, backend, rule, forwardPort, done](bool ok, const QString &problem) {
            if (backend != m_backend.get()) return;
            if (!ok) {
                done(false, problem);
                return;
            }
            m_gameRule = rule;
            m_gamePort->setTarget(forwardPort);
            retryGuestInfo();
        });
    };
    const PortForwardRule previous = std::exchange(m_gameRule, {});
    if (previous.bindAddr.isEmpty()) add();
    else m_backend->removePortForward(previous, add);
}

bool NetworkManager::openGamePort(quint16 port, QString *problem) {
    if (!m_gamePort) m_gamePort = std::make_unique<LocalGamePort>();
    return m_gamePort->open(port, problem);
}

void NetworkManager::respondJoinRequest(const QString &requestId, bool approve) {
    if (!m_infoServer) return;
    if (approve) m_infoServer->approve(requestId);
    else m_infoServer->reject(requestId);
}

void NetworkManager::kickPeer(const QString &virtualIp) {
    if (m_infoServer) m_infoServer->kick(virtualIp);
}

void NetworkManager::banPeer(const QString &virtualIp) {
    if (m_infoServer) m_infoServer->ban(virtualIp);
}

QHash<QString, QString> NetworkManager::guests() const {
    return m_infoServer ? m_infoServer->members() : QHash<QString, QString>();
}

void NetworkManager::setSharedRoom(const SharedRoom &room) {
    m_sharedRoom = room;
    if (m_infoServer) m_infoServer->setRoom(room);
}

bool NetworkManager::start(const QString &roomId, QString *problem) {
    if (problem) problem->clear();
    if (running()) {
        if (problem) *problem = QCoreApplication::translate("Network", "当前已有房间在运行");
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
                                    ? QCoreApplication::translate("Network", "联机组件未安装")
                                    : runtimeProblem;
        return false;
    }
    std::unique_ptr<NetworkBackend> backend = makeBackend(runtime, room.roomId, problem);
    if (!backend) return false;

    m_backend = std::move(backend);
    m_runtimeVersion = runtime.version;
    m_activeRoomId = room.roomId;
    m_roomScope = room.networkName + QLatin1Char('/') + room.roomId;
    m_guest = room.guest;
    m_accessMode = room.accessMode.isEmpty() ? m_accessMode : room.accessMode;
    // 先 setServerPort() 再 start() 的调用方（服务端联动、测试）已经把端口给了，
    // 不能用房间表里的旧值盖掉它；房间表里有值且当前为空时才取。
    if (m_serverPort == 0) m_serverPort = room.serverPort;
    m_hostVirtualAddress.clear();
    m_gameRule = {};
    stopInfoClient();
    // 房主先起信息服务与游戏中转口，拿到实际端口再写进引擎的 hostname 与白名单。重连时重启引擎
    // 沿用原来的服务：端口不变，批准与拉黑名单不丢。
    const bool newServer = !m_guest && !m_infoServer;
    if (newServer && !startHostInfoServer(room, problem)) {
        m_backend.reset();
        return false;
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
    config.noTun = m_noTun;
    if (!m_guest) {
        config.staticIpv4 = QStringLiteral("10.144.0.1/24");
        config.centerPort = m_infoServer->infoPort();
        config.allowedTcpPorts = {m_infoServer->infoPort(), m_infoServer->gatePort()};
    }

    if (!m_backend->start(config, problem)) {
        m_backend.reset();
        if (newServer) m_infoServer.reset();
        m_activeRoomId.clear();
        m_runtimeVersion.clear();
        return false;
    }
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
    stopInfoClient();
    m_snapshot = NetworkSnapshot{};
    m_snapshot.engine = EngineKind::EasyTier;
    emit stateChanged(RoomState::Stopped);
    return start(m_activeRoomId, problem);
}

void NetworkManager::stop(GuestAccess farewell) {
    auto retired = std::make_shared<Retired>();
    if (m_infoServer) {
        m_infoServer->disconnect(this);
        m_infoServer->stop(farewell);
        retired->server = std::move(m_infoServer);
    }
    stopInfoClient();
    if (m_gamePort) {
        // 端口马上让出来；已经接通的游戏连接和引擎一起多留一会儿，房主发的最后几个包才送得到。
        m_gamePort->close();
        retired->gamePort = std::move(m_gamePort);
    }
    if (!m_backend) return;
    const RoomState finalState = m_snapshot.state;
    const bool relayed = m_snapshot.relayActive;
    const int peers = m_snapshot.onlinePeers;
    // 可能正处在这个引擎发出的信号里，也不能当场析构它。
    m_backend->disconnect(this);
    retired->backend = std::move(m_backend);
    m_retired.push_back(retired);
    QTimer::singleShot(kFarewellMs, this, [this, item = std::weak_ptr(retired)] {
        if (const auto finished = item.lock()) m_retired.remove(finished);
    });

    const QString roomId = m_activeRoomId;
    m_activeRoomId.clear();
    m_runtimeVersion.clear();
    m_hostVirtualAddress.clear();
    m_guest = false;
    m_serverPort = 0;
    m_gameRule = {};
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
