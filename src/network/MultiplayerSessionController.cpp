/**
 * @file MultiplayerSessionController.cpp
 * @brief 会话状态映射、命令编排、诊断摘要与日志导出。
 */

#include "MultiplayerSessionController.hpp"

#include "LanDiscovery.hpp"
#include "MultiplayerConfig.hpp"
#include "NetworkManager.hpp"
#include "NetworkRuntimeManager.hpp"
#include "ScaffoldingCode.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QHostAddress>
#include <QTcpServer>
#include <QTcpSocket>
#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QTimer>

namespace Network {
namespace {

constexpr int kLogLimit = 500;


}  // namespace

MultiplayerSessionController::MultiplayerSessionController(NetworkManager *manager,
                                                           NetworkRuntimeManager *runtime,
                                                           QObject *parent)
    : QObject(parent), m_manager(manager), m_runtime(runtime) {
    m_session.reset(SessionState::Idle);
    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setSingleShot(true);
    connect(m_reconnectTimer, &QTimer::timeout, this, &MultiplayerSessionController::onReconnectTimeout);
    if (m_manager != nullptr) {
        // 设置里的发现节点：auto = 内置两个 etnode；自定义地址就只用它。
        MultiplayerConfigStore configStore;
        configStore.load();
        const QString node = configStore.config().discoveryNode.trimmed();
        if (node.isEmpty() || node == QStringLiteral("auto")) {
            m_manager->setDefaultPeers({QStringLiteral("https://etnode.zkitefly.eu.org/node1"),
                                        QStringLiteral("https://etnode.zkitefly.eu.org/node2")});
        } else {
            m_manager->setDefaultPeers({node});
        }
        connect(m_manager, &NetworkManager::stateChanged, this, &MultiplayerSessionController::onBackendState);
        connect(m_manager, &NetworkManager::snapshotChanged, this, &MultiplayerSessionController::onSnapshot);
        connect(m_manager, &NetworkManager::failed, this, &MultiplayerSessionController::onManagerFailed);
        connect(m_manager, &NetworkManager::joinAddressChanged, this,
                &MultiplayerSessionController::onJoinAddress);
        connect(m_manager, &NetworkManager::joinRequestReceived, this,
                &MultiplayerSessionController::onJoinRequest);
        connect(m_manager, &NetworkManager::logLine, this, &MultiplayerSessionController::appendLog);
        connect(m_manager, &NetworkManager::guestHostResolved, this,
                &MultiplayerSessionController::onGuestHostResolved);
    }
}

MultiplayerSessionController::~MultiplayerSessionController() {
    if (m_listener != nullptr) m_listener->stop();
    if (m_beacon != nullptr) m_beacon->stop();
}

MultiplayerSessionController::CoreStatus MultiplayerSessionController::checkCoreStatus() const {
    CoreStatus status;
    if (m_runtime == nullptr) return status;
    QString problem;
    const InstalledRuntime runtime = m_runtime->current(&problem);
    status.installed = runtime.valid;
    status.version = runtime.version;
    status.binaryPath = runtime.coreBinary;
    return status;
}

bool MultiplayerSessionController::installCore(const QString &archivePath, const RuntimePackage &package,
                                               QString *problem) {
    if (m_runtime == nullptr) {
        if (problem) *problem = tr("运行时管理器不可用");
        raiseError(MultiplayerErrorCode::CoreNotFound, QStringLiteral("core"), tr("运行时管理器不可用"));
        return false;
    }
    if (state() == SessionState::Idle) setState(SessionState::CoreMissing);
    if (state() == SessionState::CoreMissing) setState(SessionState::CoreInstalling);
    if (!m_runtime->installFromArchive(archivePath, package, problem)) {
        raiseError(MultiplayerErrorCode::CoreStartFailed, QStringLiteral("core"),
                   problem != nullptr ? *problem : tr("组件安装失败"));
        setState(SessionState::CoreMissing);
        emit coreInstallFinished(false, problem != nullptr ? *problem : QString());
        return false;
    }
    setState(SessionState::Idle, tr("组件已就绪"));
    emit coreInstallFinished(true, package.version);
    return true;
}

bool MultiplayerSessionController::installCoreFromUrl(const RuntimePackage &package,
                                                      const Downloader &downloader, QString *problem) {
    if (m_runtime == nullptr) {
        if (problem) *problem = tr("运行时管理器不可用");
        raiseError(MultiplayerErrorCode::CoreNotFound, QStringLiteral("core"), tr("运行时管理器不可用"));
        return false;
    }
    if (state() == SessionState::Idle) setState(SessionState::CoreMissing);
    if (state() == SessionState::CoreMissing) setState(SessionState::CoreInstalling);
    emit coreInstallProgress(QStringLiteral("downloading"), 0, 0);
    QString local;
    const bool ok = m_runtime->downloadAndInstall(package, downloader, &local);
    if (!ok) {
        if (problem) *problem = local;
        raiseError(MultiplayerErrorCode::CoreStartFailed, QStringLiteral("core"),
                   local.isEmpty() ? tr("组件安装失败") : local);
        setState(SessionState::CoreMissing);
        emit coreInstallFinished(false, local);
        return false;
    }
    emit coreInstallProgress(QStringLiteral("installed"), 0, 0);
    setState(SessionState::Idle, tr("组件已就绪"));
    emit coreInstallFinished(true, package.version);
    return true;
}

void MultiplayerSessionController::setReconnectPolicy(int maxAttempts, int baseDelayMs) {
    m_maxReconnect = qBound(1, maxAttempts, 20);
    m_reconnectBaseDelayMs = qBound(50, baseDelayMs, 30000);
}

void MultiplayerSessionController::probeNetwork() {
    const CoreStatus core = checkCoreStatus();
    bool available = false;
    for (const QString &node : m_discoveryNodes) {
        const QUrl url(node);
        const QString host = url.host();
        if (host.isEmpty()) continue;
        QTcpSocket socket;
        socket.connectToHost(host, url.port(443));
        if (socket.waitForConnected(1500)) {
            available = true;
            socket.abort();
            break;
        }
    }
    emit networkProbeUpdated(core.version, QStringLiteral("Unknown"), available);
}

QString MultiplayerSessionController::inviteCode() const {
    return m_manager == nullptr ? QString() : m_manager->inviteCodeFor(m_roomId);
}

QString MultiplayerSessionController::joinAddress() const {
    if (m_role == QStringLiteral("guest") && !m_mappedAddress.isEmpty()) return m_mappedAddress;
    return m_manager == nullptr ? QString() : m_manager->joinAddress();
}

bool MultiplayerSessionController::createHostRoom(const QString &displayName, const QString &accessMode,
                                                  int maxPlayers, bool watchLan, QString *problem) {
    const CoreStatus core = checkCoreStatus();
    if (!core.installed) {
        if (problem) *problem = tr("联机组件还没有安装");
        setState(SessionState::CoreMissing);
        raiseError(MultiplayerErrorCode::CoreNotFound, QStringLiteral("core"), tr("联机组件还没有安装"),
                   QString());
        return false;
    }
    if (m_manager == nullptr) {
        if (problem) *problem = tr("联机管理器不可用");
        return false;
    }
    m_manager->setAccessMode(accessMode);
    m_manager->setNoTun(true);
    const RoomRecord room = m_manager->createRoom(displayName, maxPlayers, true, problem);
    if (room.roomId.isEmpty()) {
        raiseError(MultiplayerErrorCode::Unknown, QStringLiteral("create"),
                   problem != nullptr ? *problem : tr("建房失败"));
        return false;
    }
    m_roomId = room.roomId;
    m_role = QStringLiteral("host");
    m_startedAt = QDateTime::currentDateTimeUtc();
    m_peakPeers = 0;
    m_watchingLan = watchLan;
    m_lastHost.displayName = displayName;
    m_lastHost.accessMode = accessMode;
    m_lastHost.maxPlayers = maxPlayers;
    m_lastHost.watchLan = watchLan;
    setState(SessionState::HostPreparing, tr("正在准备网络"));
    if (watchLan) watchLanWorlds(true);
    if (!m_manager->start(room.roomId, problem)) {
        raiseError(classify(problem != nullptr ? *problem : QString()), QStringLiteral("create"),
                   problem != nullptr ? *problem : tr("建房失败"));
        return false;
    }
    emitRoomInfo();
    return true;
}

void MultiplayerSessionController::watchLanWorlds(bool watch) {
    if (!watch) {
        if (m_listener != nullptr) {
            m_listener->stop();
            m_listener->deleteLater();
            m_listener = nullptr;
        }
        return;
    }
    if (m_listener != nullptr) return;
    m_listener = new LanWorldListener(this);
    connect(m_listener, &LanWorldListener::worldDetected, this, &MultiplayerSessionController::onLanWorld);
    QString problem;
    if (!m_listener->start(0, &problem)) {
        appendLog(tr("无法监听局域网世界：%1").arg(problem));
    }
}

void MultiplayerSessionController::onLanWorld(const LanWorld &world) {
    if (world.port == 0 || m_serverPort == world.port) return;
    bindManualPort(world.port);
}

bool MultiplayerSessionController::bindManualPort(quint16 port, QString *problem) {
    if (port < 1024) {
        if (problem) *problem = tr("端口必须大于 1024");
        raiseError(MultiplayerErrorCode::PortUnreachable, QStringLiteral("bind"), *problem);
        return false;
    }
    m_serverPort = port;
    if (m_manager != nullptr) m_manager->setServerPort(port);
    if (m_role == QStringLiteral("host") &&
        (state() == SessionState::HostPreparing || state() == SessionState::HostScanning)) {
        setState(SessionState::HostActive, tr("端口已确定"));
    }
    emitRoomInfo();
    return true;
}

bool MultiplayerSessionController::joinRoom(const QString &inviteCode, QString *problem) {
    QString codeProblem;
    if (!ScaffoldingCode::validate(inviteCode, &codeProblem)) {
        if (problem) *problem = codeProblem;
        raiseError(MultiplayerErrorCode::InvalidInviteCode, QStringLiteral("join"), codeProblem);
        return false;
    }
    if (m_manager == nullptr) {
        if (problem) *problem = tr("联机管理器不可用");
        return false;
    }
    const CoreStatus core = checkCoreStatus();
    if (!core.installed) {
        if (problem) *problem = tr("联机组件还没有安装");
        setState(SessionState::CoreMissing);
        raiseError(MultiplayerErrorCode::CoreNotFound, QStringLiteral("core"), tr("联机组件还没有安装"));
        return false;
    }
    if (state() == SessionState::CoreMissing) setState(SessionState::Idle);
    m_manager->setNoTun(true);
    const RoomRecord room = m_manager->joinByInvite(inviteCode, problem);
    if (room.roomId.isEmpty()) {
        raiseError(MultiplayerErrorCode::RoomNotFound, QStringLiteral("join"),
                   problem != nullptr ? *problem : tr("加入失败"));
        return false;
    }
    m_roomId = room.roomId;
    m_role = QStringLiteral("guest");
    m_lastJoinCode = inviteCode;
    m_startedAt = QDateTime::currentDateTimeUtc();
    m_peakPeers = 0;
    setState(SessionState::GuestConnecting, tr("正在连接房主"));
    if (!m_manager->start(room.roomId, problem)) {
        raiseError(classify(problem != nullptr ? *problem : QString()), QStringLiteral("join"),
                   problem != nullptr ? *problem : tr("加入失败"));
        return false;
    }
    emitRoomInfo();
    return true;
}

bool MultiplayerSessionController::resetInviteCode(QString *problem) {
    if (m_manager == nullptr) return false;
    if (problem) problem->clear();
    const bool hostActive = m_role == QStringLiteral("host") && m_manager->running();
    if (!hostActive) {
        const QString code = m_manager->resetInvite(m_roomId, problem);
        if (code.isEmpty()) return false;
        emitRoomInfo();
        return true;
    }
    // U/ 码就是网络名 + 密钥，换码等于换网络：旧码立刻失效，已连成员会断开。
    // 首版按「换网络并重启引擎」处理，界面在调用前加一次确认。
    const QString roomId = m_roomId;
    m_resetting = true;
    m_manager->stop();
    QString local;
    const QString code = m_manager->resetInvite(roomId, &local);
    bool ok = !code.isEmpty();
    if (ok && !m_manager->start(roomId, &local)) ok = false;
    m_resetting = false;
    if (!ok) {
        if (problem) *problem = local.isEmpty() ? tr("重置邀请码失败") : local;
        raiseError(classify(local), QStringLiteral("reset"),
                   local.isEmpty() ? tr("重置邀请码失败") : local);
        return false;
    }
    emitRoomInfo();
    return true;
}

void MultiplayerSessionController::respondJoinRequest(const QString &requestId, bool approve) {
    if (m_manager != nullptr) m_manager->respondJoinRequest(requestId, approve);
}

void MultiplayerSessionController::kickPeer(const QString &virtualIp) {
    if (m_manager != nullptr) m_manager->kickPeer(virtualIp);
}

void MultiplayerSessionController::banPeer(const QString &virtualIp) {
    if (m_manager != nullptr) m_manager->banPeer(virtualIp);
}

void MultiplayerSessionController::closeRoom() {
    stopReconnect();
    if (m_manager != nullptr) m_manager->stop();
    finishSession(QStringLiteral("HostClosedBySelf"));
}

void MultiplayerSessionController::leaveRoom() {
    stopReconnect();
    if (m_manager != nullptr) m_manager->stop();
    finishSession(QStringLiteral("LeftBySelf"));
}

void MultiplayerSessionController::cancel() { resetToIdle(); }

void MultiplayerSessionController::retry() {
    if (state() != SessionState::Error) return;
    stopReconnect();
    QString problem;
    if (!m_lastJoinCode.isEmpty()) {
        joinRoom(m_lastJoinCode, &problem);
        return;
    }
    if (!m_lastHost.displayName.isEmpty()) {
        createHostRoom(m_lastHost.displayName, m_lastHost.accessMode, m_lastHost.maxPlayers,
                       m_lastHost.watchLan, &problem);
        return;
    }
    if (m_role == QStringLiteral("host")) setState(SessionState::HostPreparing, tr("重试建房"));
    else setState(SessionState::GuestConnecting, tr("重试加入"));
}

void MultiplayerSessionController::scheduleReconnect(const QString &reason) {
    ++m_reconnectAttempt;
    const int shift = qMin(m_reconnectAttempt - 1, 5);
    const int delay = qMin(30000, m_reconnectBaseDelayMs * (1 << shift));
    m_reconnecting = true;
    if (!setState(SessionState::Reconnecting, reason)) return;
    emit reconnectProgress(m_reconnectAttempt, m_maxReconnect, delay, reason);
    m_reconnectTimer->start(delay);
}

void MultiplayerSessionController::stopReconnect() {
    m_reconnecting = false;
    m_reconnectAttempt = 0;
    if (m_reconnectTimer != nullptr) m_reconnectTimer->stop();
}

void MultiplayerSessionController::onReconnectTimeout() {
    if (!m_reconnecting || m_manager == nullptr) return;
    QString problem;
    bool ok = m_manager->restart(&problem);
    if (!ok && !m_roomId.isEmpty()) ok = m_manager->start(m_roomId, &problem);
    if (ok) {
        emit reconnectProgress(0, m_maxReconnect, 0, tr("已重新连接"));
        return;
    }
    if (m_reconnectAttempt >= m_maxReconnect) {
        m_reconnecting = false;
        raiseError(classify(problem), QStringLiteral("reconnect"),
                   problem.isEmpty() ? tr("重连失败") : problem);
        return;
    }
    scheduleReconnect(problem);
}

void MultiplayerSessionController::resetToIdle() {
    stopReconnect();
    if (m_manager != nullptr && m_manager->running()) m_manager->stop();
    if (m_listener != nullptr) watchLanWorlds(false);
    if (m_beacon != nullptr) {
        m_beacon->stop();
        m_beacon->deleteLater();
        m_beacon = nullptr;
    }
    m_roomId.clear();
    m_role.clear();
    m_serverPort = 0;
    m_localMapPort = 0;
    m_mappedAddress.clear();
    m_watchingLan = false;
    setState(SessionState::Idle, tr("已回到空闲页"));
}

void MultiplayerSessionController::onBackendState(RoomState room) {
    switch (room) {
    case RoomState::Starting:
    case RoomState::RpcReady:
    case RoomState::NetworkConnecting:
        if (m_role == QStringLiteral("host")) setState(SessionState::HostPreparing);
        else if (!m_role.isEmpty()) setState(SessionState::GuestConnecting);
        break;
    case RoomState::NetworkReady:
        if (state() == SessionState::Reconnecting) {
            if (m_role == QStringLiteral("host")) {
                setState(SessionState::HostActive, tr("已重新连接"));
                stopReconnect();
            } else if (!joinAddress().isEmpty()) {
                setState(SessionState::GuestActive, tr("已重新连接"));
                stopReconnect();
            }
            break;
        }
        if (m_role == QStringLiteral("host")) {
            if (m_serverPort > 0) setState(SessionState::HostActive, tr("网络已就绪"));
            else setState(SessionState::HostScanning, tr("等待局域网世界"));
        }
        break;
    case RoomState::PeerConnecting:
    case RoomState::PeerOnline:
    case RoomState::P2pEstablished:
    case RoomState::RelayDetected:
        if (m_role == QStringLiteral("host")) setState(SessionState::HostActive);
        else if (!joinAddress().isEmpty()) setState(SessionState::GuestActive, tr("已加入房间"));
        if (state() == SessionState::HostActive || state() == SessionState::GuestActive) stopReconnect();
        break;
    case RoomState::Failed:
        raiseError(classify(m_lastError), QStringLiteral("network"),
                   m_lastError.isEmpty() ? tr("联机引擎失败") : m_lastError);
        break;
    case RoomState::Stopping:
        break;
    case RoomState::Stopped:
        // 重启引擎（让位 / 加端口转发 / 换邀请码）会短暂 Stopped，不算会话结束。
        if (m_reconnecting || m_resetting || (m_manager != nullptr && m_manager->restarting())) break;
        if (state() == SessionState::Ended || state() == SessionState::Idle) break;
        finishSession(m_role == QStringLiteral("host") ? QStringLiteral("HostClosedBySelf")
                                                       : QStringLiteral("LeftBySelf"));
        break;
    }
}

void MultiplayerSessionController::onSnapshot(const NetworkSnapshot &snapshot) {
    const int online = snapshot.onlinePeers;
    m_peakPeers = qMax(m_peakPeers, online);
    emit peersUpdated(online, snapshot.p2pPeers, snapshot.relayActive);
    emit peerListUpdated(snapshot.peers, snapshot.localVirtualIp);
    if (m_manager != nullptr) m_serverPort = m_manager->serverPort();
    if (m_role == QStringLiteral("host") && state() == SessionState::HostPreparing && m_serverPort > 0) {
        setState(SessionState::HostActive, tr("端口已确定"));
    }
    if (m_role == QStringLiteral("guest") && state() == SessionState::GuestConnecting &&
        !joinAddress().isEmpty()) {
        setState(SessionState::GuestActive, tr("已加入房间"));
    }
    if (state() == SessionState::Reconnecting && snapshot.networkReady &&
        snapshot.state != RoomState::Failed) {
        if (m_role == QStringLiteral("guest") && !joinAddress().isEmpty()) {
            setState(SessionState::GuestActive, tr("已重新连接"));
            stopReconnect();
        } else if (m_role == QStringLiteral("host") && m_serverPort > 0) {
            setState(SessionState::HostActive, tr("已重新连接"));
            stopReconnect();
        }
    }
}

void MultiplayerSessionController::onManagerFailed(const QString &reason) {
    m_lastError = reason;
    if ((state() == SessionState::HostActive || state() == SessionState::GuestActive) &&
        m_reconnectAttempt < m_maxReconnect) {
        scheduleReconnect(reason);
        return;
    }
    raiseError(classify(reason), QStringLiteral("network"), reason);
}

void MultiplayerSessionController::onJoinAddress(const QString &address) {
    Q_UNUSED(address);
    if (m_role == QStringLiteral("guest") && state() == SessionState::GuestConnecting &&
        !joinAddress().isEmpty()) {
        setState(SessionState::GuestActive, tr("已加入房间"));
    }
    emitRoomInfo();
}

void MultiplayerSessionController::onJoinRequest(const QString &requestId, const QString &virtualIp) {
    emit joinRequestReceived(requestId, virtualIp);
}

void MultiplayerSessionController::onGuestHostResolved(const QString &hostAddress, quint16 serverPort) {
    if (m_role != QStringLiteral("guest") || hostAddress.isEmpty() || serverPort == 0) return;
    if (m_manager == nullptr) return;
    // 已经把同一个游戏端口映射过了：只补一次广播与界面，不再重启引擎（否则信息连接与
    // 心跳会断，还会来回重启）。
    if (m_localMapPort != 0 && m_serverPort == serverPort && m_mappedAddress ==
            QStringLiteral("127.0.0.1:%1").arg(m_localMapPort)) {
        emitRoomInfo();
        return;
    }
    // 无网卡模式：把宿主回环端口映射到房主虚拟地址；引擎要带这条规则重启一次。
    quint16 localPort = 0;
    if (m_localMapPort != 0) {
        localPort = m_localMapPort;
    } else {
        for (quint16 candidate = 25565; candidate < 25565 + 100; ++candidate) {
            QTcpServer probe;
            if (probe.listen(QHostAddress::LocalHost, candidate)) {
                localPort = candidate;
                probe.close();
                break;
            }
        }
    }
    if (localPort == 0) {
        raiseError(MultiplayerErrorCode::PortInUse, QStringLiteral("map"),
                   tr("本机没有可用的回环映射端口"));
        return;
    }
    m_manager->ensureGuestForward(serverPort, localPort, hostAddress);
    QString problem;
    bool ready = false;
    // 2.6.4 可以用 easytier-cli 热加转发规则：不重启引擎，信息连接与心跳不断。
    if (m_manager->applyPortForwardNow()) {
        ready = true;
    } else {
        // 重启期间：引擎会发一次 Stopped，按「会话没结束」处理（见 onBackendState）。
        m_resetting = true;
        ready = m_manager->restart(&problem);
        m_resetting = false;
    }
    if (!ready) {
        raiseError(classify(problem), QStringLiteral("map"),
                   problem.isEmpty() ? tr("重启联机引擎失败") : problem);
        return;
    }
    m_localMapPort = localPort;
    m_mappedAddress = QStringLiteral("127.0.0.1:%1").arg(localPort);
    if (m_beacon == nullptr) m_beacon = new LanWorldBeacon(this);
    QString beaconProblem;
    if (!m_beacon->start(localPort, tr("WTFML 联机房间"), &beaconProblem)) {
        appendLog(tr("无法广播局域网世界：%1").arg(beaconProblem));
    }
    // 重启后联机信息连接会被重置重建；状态拉回 GuestActive。
    if (state() == SessionState::GuestConnecting) setState(SessionState::GuestActive, tr("已加入房间"));
    emitRoomInfo();
}

bool MultiplayerSessionController::setState(SessionState next, const QString &reason) {
    if (next == state()) return true;
    const SessionState previous = m_session.state();
    if (!m_session.transitionTo(next, reason)) {
        appendLog(tr("忽略非法状态迁移：%1 → %2")
                      .arg(SessionStateMachine::stateKey(previous),
                           SessionStateMachine::stateKey(next)));
        return false;
    }
    emit stateChanged(previous, next, QDateTime::currentMSecsSinceEpoch());
    emitRoomInfo();
    return true;
}

void MultiplayerSessionController::raiseError(MultiplayerErrorCode code, const QString &stage,
                                              const QString &message, const QString &rawDetail) {
    m_lastError = message;
    m_session.reset(SessionState::Error, message);
    emit stateChanged(SessionState::Error, SessionState::Error, QDateTime::currentMSecsSinceEpoch());
    QString detail = rawDetail;
    if (code == MultiplayerErrorCode::DirectConnectFailed ||
        code == MultiplayerErrorCode::HostNotFound) {
        const QString nat = natSummary();
        if (!nat.isEmpty()) detail += QStringLiteral("\nNAT: ") + nat;
    }
    emit errorOccurred(code, stage, message, SessionStateMachine::errorSuggestion(code), detail);
}

MultiplayerErrorCode MultiplayerSessionController::classify(const QString &text) const {
    if (text.contains(QStringLiteral("超时"))) return MultiplayerErrorCode::HandshakeTimeout;  // i18n-ignore 内部归类关键字
    if (text.contains(QStringLiteral("直连"))) return MultiplayerErrorCode::DirectConnectFailed;  // i18n-ignore 内部归类关键字
    if (text.contains(QStringLiteral("找不到")) || text.contains(QStringLiteral("未找到")) ||  // i18n-ignore 内部归类关键字
        text.contains(QStringLiteral("没有找到")))  // i18n-ignore 内部归类关键字
        return MultiplayerErrorCode::HostNotFound;
    if (text.contains(QStringLiteral("网卡")) || text.contains(QStringLiteral("权限")))  // i18n-ignore 内部归类关键字
        return MultiplayerErrorCode::VirtualNicFailed;
    if (text.contains(QStringLiteral("端口"))) return MultiplayerErrorCode::PortInUse;  // i18n-ignore 内部归类关键字
    return MultiplayerErrorCode::Unknown;
}

void MultiplayerSessionController::finishSession(const QString &reason) {
    if (state() == SessionState::Ended || state() == SessionState::Idle) return;
    const int duration = m_startedAt.isValid()
                             ? static_cast<int>(m_startedAt.secsTo(QDateTime::currentDateTimeUtc()))
                             : 0;
    if (!setState(SessionState::Ended, reason)) return;
    emit sessionEnded(reason, duration, m_peakPeers);
    m_roomId.clear();
    m_role.clear();
    m_serverPort = 0;
    m_localMapPort = 0;
    m_mappedAddress.clear();
    m_watchingLan = false;
    if (m_listener != nullptr) watchLanWorlds(false);
    if (m_beacon != nullptr) {
        m_beacon->stop();
        m_beacon->deleteLater();
        m_beacon = nullptr;
    }
}

void MultiplayerSessionController::emitRoomInfo() {
    emit roomInfoUpdated(m_roomId, inviteCode(), m_role, joinAddress(), m_serverPort);
}

void MultiplayerSessionController::appendLog(const QString &line) {
    if (line.isEmpty()) return;
    m_log.append(masked(line));
    while (m_log.size() > kLogLimit) m_log.removeFirst();
}

QString MultiplayerSessionController::masked(const QString &text) const {
    QString out = text;
    const QString code = inviteCode();
    if (!code.isEmpty()) out.replace(code, QStringLiteral("U/****"));
    // 公网 IPv4 遮盖；本机、虚拟网、私有网段与多播地址保留。
    static const QRegularExpression ipPattern(QStringLiteral("\\b(?:\\d{1,3}\\.){3}\\d{1,3}\\b"));
    QString result;
    int last = 0;
    auto it = ipPattern.globalMatch(out);
    while (it.hasNext()) {
        const auto match = it.next();
        result += out.mid(last, match.capturedStart() - last);
        const QString ip = match.captured(0);
        const bool privateIp = ip.startsWith(QStringLiteral("10.")) ||
                               ip.startsWith(QStringLiteral("127.")) ||
                               ip.startsWith(QStringLiteral("192.168.")) ||
                               ip.startsWith(QStringLiteral("169.254.")) ||
                               ip.startsWith(QStringLiteral("224.")) ||
                               ip.startsWith(QStringLiteral("172.16.")) ||
                               ip.startsWith(QStringLiteral("172.17.")) ||
                               ip.startsWith(QStringLiteral("172.18.")) ||
                               ip.startsWith(QStringLiteral("172.19.")) ||
                               ip.startsWith(QStringLiteral("172.2")) ||
                               ip.startsWith(QStringLiteral("172.30.")) ||
                               ip.startsWith(QStringLiteral("172.31."));
        result += privateIp ? ip : QStringLiteral("x.x.x.x");
        last = match.capturedEnd();
    }
    result += out.mid(last);
    return result;
}

QString MultiplayerSessionController::diagnosticsSummary() const {
    const CoreStatus core = checkCoreStatus();
    const NetworkSnapshot snapshot = m_manager != nullptr ? m_manager->snapshot() : NetworkSnapshot{};
    QString summary;
    summary += QStringLiteral("state=%1 role=%2 engine=%3 version=%4\n")
                   .arg(SessionStateMachine::stateKey(state()), m_role, core.engineId, core.version);
    summary += QStringLiteral("serverPort=%1 peers=%2 p2p=%3 relay=%4\n")
                   .arg(m_serverPort)
                   .arg(snapshot.onlinePeers)
                   .arg(snapshot.p2pPeers)
                   .arg(snapshot.relayActive ? QStringLiteral("yes") : QStringLiteral("no"));
    summary += QStringLiteral("address=%1\n").arg(joinAddress());
    const QString nat = natSummary();
    if (!nat.isEmpty()) summary += QStringLiteral("nat=%1\n").arg(nat);
    return summary;
}

QString MultiplayerSessionController::natSummary() const {
    if (m_manager == nullptr) return {};
    const NetworkSnapshot snapshot = m_manager->snapshot();
    QStringList parts;
    for (const PeerInfo &peer : snapshot.peers) {
        if (peer.natType.isEmpty()) continue;
        parts << QStringLiteral("%1(%2)").arg(peer.virtualIp, peer.natType);
    }
    return parts.join(QLatin1Char(' '));
}

bool MultiplayerSessionController::exportLogs(const QString &directory, QString *problem) {
    if (directory.isEmpty()) {
        if (problem) *problem = tr("导出目录为空");
        return false;
    }
    if (!QDir().mkpath(directory)) {
        if (problem) *problem = tr("导出目录不可用：%1").arg(directory);
        return false;
    }
    QFile file(QDir(directory).filePath(QStringLiteral("multiplayer.log")));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (problem) *problem = tr("日志写入失败：%1").arg(file.errorString());
        return false;
    }
    file.write("# WTFML multiplayer diagnostics\n");
    file.write(masked(diagnosticsSummary()).toUtf8());
    file.write("\n--- log ---\n");
    for (const QString &line : m_log) file.write(masked(line).toUtf8() + '\n');
    file.close();
    return true;
}

}  // namespace Network
