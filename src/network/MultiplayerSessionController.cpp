/**
 * @file MultiplayerSessionController.cpp
 * @brief 会话状态推进、命令编排、组件安装、诊断摘要与日志导出。
 */

#include "MultiplayerSessionController.hpp"
#include "util/DiagnosticRedaction.hpp"

#include "MultiplayerConfig.hpp"
#include "NetworkManager.hpp"
#include "ScaffoldingCode.hpp"
#include "download/ResumableDownload.hpp"
#include "util/AppPaths.hpp"
#include "util/ServerPing.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHostAddress>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopedValueRollback>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <utility>

namespace Network {
namespace {

constexpr int kLogLimit = 500;
constexpr int kLanTickMs = 1000;
/// 游戏每 1.5 秒广播一次：等够一轮，同时开着的另一个世界也该出现了，再决定要不要自动绑定。
constexpr int kLanSettleMs = 2000;
constexpr int kLanLostSeconds = 10;
constexpr int kProbeTimeoutMs = 3000;
/// 共享端口：每隔这么久看一次服务还在不在，连着两次连不上才算停了。
constexpr int kPortTickMs = 3000;
constexpr int kPortMisses = 2;
/// 引擎重启后等它连上的时间，超过算这次重连失败。
constexpr int kReconnectWaitMs = 20000;
/// 房客：这么久还没在网络里找到房主就报错；找到之后再给同样长的时间连通。
constexpr int kJoinTimeoutMs = 30000;
/// 房主：这么久还没连上任何发现节点就报错；没连上节点时别人找不到这里。
constexpr int kNodeTimeoutMs = 30000;
/// 房客：引擎还好、只是房主没应答时，前几次重连只重拨，不重启引擎（重启会换虚拟 IP）。
constexpr int kRedialAttempts = 2;

MultiplayerConfig loadConfig() {
    MultiplayerConfigStore store;
    store.load();
    return store.config();
}

QString roleKey(SessionRole role) {
    switch (role) {
    case SessionRole::Host: return QStringLiteral("host");
    case SessionRole::Guest: return QStringLiteral("guest");
    case SessionRole::None: break;
    }
    return QStringLiteral("none");
}

bool fail(QString *problem, const QString &reason) {
    if (problem) *problem = reason;
    return false;
}

}  // namespace

MultiplayerSessionController::MultiplayerSessionController(QObject *parent) : QObject(parent) {
    const QString root = AppPaths::launcherRuntimeDir() + QStringLiteral("/multiplayer");
    const QString runtimeRoot = root + QStringLiteral("/runtime");
    m_ownedRuntime = std::make_unique<NetworkRuntimeManager>(runtimeRoot);
    m_runtime = m_ownedRuntime.get();
    m_manager = new NetworkManager(root + QStringLiteral("/rooms"), runtimeRoot, this);
    connectManager();
}

MultiplayerSessionController::MultiplayerSessionController(NetworkManager *manager,
                                                           NetworkRuntimeManager *runtime,
                                                           QObject *parent)
    : QObject(parent), m_manager(manager), m_runtime(runtime) {
    connectManager();
}

MultiplayerSessionController::~MultiplayerSessionController() {
    // 析构途中不再处理引擎收尾时发的信号。
    m_manager->disconnect(this);
    m_manager->stop();
}

void MultiplayerSessionController::connectManager() {
    m_package = NetworkRuntimeManager::defaultPackage();
    m_session.reset(checkCoreStatus().installed ? SessionState::Idle : SessionState::CoreMissing);
    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setSingleShot(true);
    connect(m_reconnectTimer, &QTimer::timeout, this, &MultiplayerSessionController::onReconnectTimeout);
    m_joinTimer = new QTimer(this);
    m_joinTimer->setSingleShot(true);
    m_joinTimer->setInterval(kJoinTimeoutMs);
    connect(m_joinTimer, &QTimer::timeout, this, &MultiplayerSessionController::onJoinTimeout);
    m_nodeTimer = new QTimer(this);
    m_nodeTimer->setSingleShot(true);
    m_nodeTimer->setInterval(kNodeTimeoutMs);
    connect(m_nodeTimer, &QTimer::timeout, this, &MultiplayerSessionController::onHostNodeTimeout);
    m_lanTimer = new QTimer(this);
    m_lanTimer->setInterval(kLanTickMs);
    connect(m_lanTimer, &QTimer::timeout, this, &MultiplayerSessionController::onLanTick);
    m_portTimer = new QTimer(this);
    m_portTimer->setInterval(kPortTickMs);
    connect(m_portTimer, &QTimer::timeout, this, &MultiplayerSessionController::probePort);

    // 引擎状态变化一定伴随一次快照，会话只跟快照走；失败原因走 failed。
    connect(m_manager, &NetworkManager::snapshotChanged, this, &MultiplayerSessionController::onSnapshot);
    connect(m_manager, &NetworkManager::failed, this, &MultiplayerSessionController::onManagerFailed);
    connect(m_manager, &NetworkManager::joinRequestReceived, this,
            &MultiplayerSessionController::onJoinRequest);
    connect(m_manager, &NetworkManager::joinRequestExpired, this,
            &MultiplayerSessionController::onJoinRequestExpired);
    connect(m_manager, &NetworkManager::logLine, this, &MultiplayerSessionController::appendLog);
    connect(m_manager, &NetworkManager::guestsChanged, this, &MultiplayerSessionController::updateMembers);
    connect(m_manager, &NetworkManager::guestAccessChanged, this,
            &MultiplayerSessionController::onGuestAccess);
    connect(m_manager, &NetworkManager::guestRoomReceived, this, &MultiplayerSessionController::onGuestRoom);
    connect(m_manager, &NetworkManager::guestHostLost, this, &MultiplayerSessionController::onGuestHostLost);
    connect(m_manager, &NetworkManager::guestHostResolved, this,
            &MultiplayerSessionController::onGuestHostResolved);
}

// ---------------------------------------------------------------------------
// 联机组件
// ---------------------------------------------------------------------------

CoreStatus MultiplayerSessionController::checkCoreStatus() const {
    const InstalledRuntime runtime = m_runtime->current();
    if (!runtime.valid) return {};
    return {true, runtime.version, runtime.coreBinary};
}

bool MultiplayerSessionController::beginInstall(QString *problem) {
    if (state() == SessionState::CoreInstalling) return fail(problem, tr("联机组件正在安装。"));
    // 引擎程序正在运行，替换不了。
    if (sessionLive()) return fail(problem, tr("房间运行期间无法更换联机组件。"));
    m_manager->stop();
    m_manager->finishRetiring();
    clearSession();
    m_installProgress = {};
    enter(SessionState::CoreInstalling, ConnectStep::None);
    return true;
}

bool MultiplayerSessionController::installCore(QString *problem) {
    // 目标路径固定：取消或断网后再装，能接着上次的部分下。
    const QDir dir(QDir(m_runtime->installRoot()).filePath(QStringLiteral(".download")));
    if (!dir.mkpath(QStringLiteral("."))) return fail(problem, tr("无法创建目录：%1").arg(dir.path()));
    if (!beginInstall(problem)) return false;
    const QString target = dir.absoluteFilePath(m_package.archiveUrl.fileName());
    if (m_download == nullptr) {
        m_download = new ResumableDownload(this);
        connect(m_download, &ResumableDownload::transferBytes, this,
                [this](qint64 bytes) { m_transferredBytes += bytes; });
        connect(m_download, &ResumableDownload::progress, this, [this](qint64 done, qint64 total) {
            m_downloadRate.sample(m_downloadClock.elapsed(), m_transferredBytes);
            m_installProgress.receivedBytes = done;
            m_installProgress.totalBytes = total;
            m_installProgress.bytesPerSecond = m_downloadRate.bytesPerSecond(m_downloadClock.elapsed());
            emit coreInstallProgress(m_installProgress);
        });
    }
    // 每次重连 finished：目标路径随包名走。
    disconnect(m_download, &ResumableDownload::finished, this, nullptr);
    connect(m_download, &ResumableDownload::finished, this, [this, target](bool ok, const QString &error) {
        if (ok) runInstall(target, true);
        else finishInstall(MultiplayerErrorCode::CoreNotFound, error);
    });
    m_transferredBytes = 0;
    m_downloadRate.reset();
    m_downloadClock.start();
    m_installProgress.totalBytes = qMax<qint64>(0, m_package.sizeBytes);
    emit coreInstallProgress(m_installProgress);
    m_download->start(m_package.archiveUrl, target, {}, m_package.sizeBytes);
    return true;
}

bool MultiplayerSessionController::importCore(const QString &archivePath, QString *problem) {
    if (!QFileInfo(archivePath).isFile()) return fail(problem, tr("文件不存在：%1").arg(archivePath));
    if (!beginInstall(problem)) return false;
    runInstall(archivePath, false);
    return true;
}

void MultiplayerSessionController::runInstall(const QString &archivePath, bool downloaded) {
    m_installProgress.phase = CoreInstallPhase::Verifying;
    emit coreInstallProgress(m_installProgress);
    const quint64 serial = ++m_installSerial;
    const RuntimePackage package = m_package;
    const QString root = m_runtime->installRoot();
    (void)QtConcurrent::run([archivePath, package] {
        return NetworkRuntimeManager::verifySha256(archivePath, package.sha256);
    }).then(this, [this, serial, archivePath, downloaded, package, root](bool intact) {
        if (serial != m_installSerial) return;
        if (!intact) {
            if (downloaded) QFile::remove(archivePath);
            finishInstall(MultiplayerErrorCode::CoreChecksumMismatch, tr("联机组件包校验不通过"));
            return;
        }
        m_installProgress.phase = CoreInstallPhase::Extracting;
        emit coreInstallProgress(m_installProgress);
        (void)QtConcurrent::run([archivePath, package, root] {
            QString reason;
            const bool ok = NetworkRuntimeManager(root).installFromArchive(archivePath, package, &reason);
            return std::pair(ok, reason);
        }).then(this, [this, archivePath, downloaded](const std::pair<bool, QString> &result) {
            if (downloaded) QFile::remove(archivePath);
            finishInstall(result.first ? MultiplayerErrorCode::None : MultiplayerErrorCode::CoreStartFailed,
                          result.second);
        });
    });
}

void MultiplayerSessionController::finishInstall(MultiplayerErrorCode code, const QString &message) {
    const CoreStatus core = checkCoreStatus();
    enter(core.installed ? SessionState::Idle : SessionState::CoreMissing, ConnectStep::None);
    if (code == MultiplayerErrorCode::None) {
        emit coreInstallFinished(core.version);
        return;
    }
    appendLog(tr("联机组件安装失败：%1").arg(message));
    emit coreInstallFailed(code, message);
}

bool MultiplayerSessionController::cancelCoreInstall() {
    if (state() != SessionState::CoreInstalling || m_installProgress.phase == CoreInstallPhase::Extracting) {
        return false;
    }
    if (m_installProgress.phase == CoreInstallPhase::Downloading && !m_download->cancel()) return false;
    ++m_installSerial;
    enter(checkCoreStatus().installed ? SessionState::Idle : SessionState::CoreMissing, ConnectStep::None);
    return true;
}

// ---------------------------------------------------------------------------
// 会话的开始与结束
// ---------------------------------------------------------------------------

bool MultiplayerSessionController::sessionLive() const {
    switch (state()) {
    case SessionState::HostPreparing:
    case SessionState::HostScanning:
    case SessionState::HostActive:
    case SessionState::GuestConnecting:
    case SessionState::GuestActive:
    case SessionState::Reconnecting:
        return true;
    default:
        return false;
    }
}

bool MultiplayerSessionController::canStartSession(QString *problem) {
    if (sessionLive()) return fail(problem, tr("当前已有房间在运行。"));
    if (state() == SessionState::CoreInstalling) return fail(problem, tr("联机组件正在安装。"));
    if (!checkCoreStatus().installed) {
        resetToIdle();
        enter(SessionState::CoreMissing, ConnectStep::None);
        return fail(problem, tr("联机组件未安装。"));
    }
    if (state() == SessionState::CoreMissing) enter(SessionState::Idle, ConnectStep::None);
    if (state() == SessionState::Ended) resetToIdle();
    m_manager->setDefaultPeers(loadConfig().discoveryNodes());
    m_manager->setNoTun(true);
    return true;
}

void MultiplayerSessionController::beginSession(SessionRole role, const QString &playerName) {
    clearSession();
    m_playerName = playerName;
    m_room.role = role;
    m_logStartedAt = QDateTime::currentDateTimeUtc();
    m_broadcastWorldName = loadConfig().broadcastWorldName;
    m_members = {selfMember()};
    m_peakMembers = 1;
}

void MultiplayerSessionController::clearSession() {
    const bool hadRoom = m_room.role != SessionRole::None;
    stopReconnect();
    stopLan();
    stopBeacon();
    clearRequests();
    m_room = {};
    m_roomId.clear();
    m_log.clear();
    m_logStartedAt = {};
    m_error = {};
    m_members.clear();
    m_peakMembers = 0;
    m_peakServerPlayers = 0;
    m_joinTimer->stop();
    m_nodeTimer->stop();
    m_hostIp.clear();
    m_hostGamePort = 0;
    m_hostSeen = false;
    m_nodeSeen = false;
    m_guestListKnown = false;
    m_guestList.clear();
    m_ownIps.clear();
    m_networkUp = false;
    if (!hadRoom) return;
    emit roomInfoUpdated(m_room);
    emit membersUpdated(m_members);
}

void MultiplayerSessionController::stopLan() {
    m_lanTimer->stop();
    m_portTimer->stop();
    ++m_portGeneration;
    m_queryingServer = false;
    if (m_listener != nullptr) {
        m_listener->stop();
        m_listener->deleteLater();
        m_listener = nullptr;
    }
    if (m_worlds.isEmpty()) return;
    m_worlds.clear();
    emit lanWorldsUpdated(m_worlds);
}

void MultiplayerSessionController::stopBeacon() {
    if (m_beacon != nullptr) {
        m_beacon->stop();
        m_beacon->deleteLater();
        m_beacon = nullptr;
    }
    m_room.lanAnnounced = false;
}

void MultiplayerSessionController::clearRequests() {
    const QList<JoinRequest> requests = std::exchange(m_requests, {});
    for (const JoinRequest &request : requests) emit joinRequestExpired(request.id);
}

void MultiplayerSessionController::enter(SessionState next, ConnectStep step) {
    const SessionState previous = state();
    if (!m_session.transitionTo(next)) {
        appendLog(tr("忽略非法状态迁移：%1 → %2")
                      .arg(SessionStateMachine::stateKey(previous), SessionStateMachine::stateKey(next)));
        return;
    }
    const bool stepMoved = std::exchange(m_step, step) != step;
    if (previous != next) emit stateChanged(previous, next, QDateTime::currentMSecsSinceEpoch());
    if (stepMoved) emit stepChanged(step);
}

void MultiplayerSessionController::enterActive(SessionState next, ConnectStep step) {
    stopReconnect();
    if (!m_room.startedAt.isValid()) m_room.startedAt = QDateTime::currentDateTimeUtc();
    enter(next, step);
}

void MultiplayerSessionController::raiseError(MultiplayerErrorCode code, const QString &stage,
                                              const QString &message, const QString &rawDetail) {
    if (!sessionLive()) return;
    m_error = {};
    m_error.code = code;
    m_error.stage = stage;
    m_error.message = message;
    m_error.rawDetail = rawDetail;
    for (const MemberInfo &member : std::as_const(m_members)) {
        if (member.isSelf) m_error.selfNat = member.natType;
        else if (member.isHost) m_error.hostNat = member.natType;
    }
    appendLog(QStringLiteral("%1 [%2] %3").arg(SessionStateMachine::errorKey(code), stage, message));
    stopReconnect();
    m_joinTimer->stop();
    m_nodeTimer->stop();
    stopBeacon();
    m_room.localAddress.clear();
    m_room.awaitingApproval = false;
    enter(SessionState::Error, m_step);
    emit errorOccurred(m_error);
    emit roomInfoUpdated(m_room);
    stopLan();
    clearRequests();
    m_manager->stop();
}

void MultiplayerSessionController::endSession(EndReason reason) {
    if (!sessionLive()) return;
    const int duration = m_room.startedAt.isValid()
                             ? static_cast<int>(m_room.startedAt.secsTo(QDateTime::currentDateTimeUtc()))
                             : 0;
    stopReconnect();
    m_joinTimer->stop();
    m_nodeTimer->stop();
    stopBeacon();
    m_room.localAddress.clear();
    m_room.awaitingApproval = false;
    enter(SessionState::Ended, m_step);
    emit sessionEnded(reason, duration, m_room.source == HostSource::Server ? m_peakServerPlayers : m_peakMembers);
    emit roomInfoUpdated(m_room);
    stopLan();
    clearRequests();
    m_manager->stop();
}

// ---------------------------------------------------------------------------
// 建房
// ---------------------------------------------------------------------------

bool MultiplayerSessionController::createHostRoom(const HostRoomRequest &request, QString *problem) {
    const QString playerName = request.playerName.trimmed();
    if (playerName.isEmpty()) return fail(problem, tr("玩家名不能为空。"));
    if (request.maxPlayers < 2 || request.maxPlayers > 32) {
        return fail(problem, tr("人数上限应为 2–32。"));
    }
    if (request.source != HostSource::LanWorld && request.port < 1024) {
        return fail(problem, tr("端口应为 1024–65535 之间的整数。"));
    }
    if (!canStartSession(problem)) return false;
    m_manager->setAccessMode(request.accessMode);
    const RoomRecord room = m_manager->createRoom(playerName, request.maxPlayers, true, problem);
    if (room.roomId.isEmpty()) return false;

    m_lastHost = request;
    beginSession(SessionRole::Host, playerName);
    m_roomId = room.roomId;
    m_room.roomName = request.roomName.trimmed();
    m_room.hostName = playerName;
    m_room.inviteCode = room.inviteCode;
    m_room.accessMode = m_manager->accessMode();
    m_room.maxPlayers = request.maxPlayers;
    m_room.game = request.game;
    prepareHostNetwork(QStringLiteral("create"));
    emit membersUpdated(m_members);
    if (request.source == HostSource::LanWorld) watchLanWorlds();
    else bindSource(request.source, request.port, {});

    QString reason;
    const QScopedValueRollback guard(m_startingEngine, true);
    if (!m_manager->start(m_roomId, &reason)) {
        raiseError(engineFailureCode(), QStringLiteral("create"), reason);
    }
    return true;
}

void MultiplayerSessionController::watchLanWorlds() {
    if (m_room.role != SessionRole::Host || !sessionLive()) return;
    stopLan();
    m_listener = new LanWorldListener(this);
    connect(m_listener, &LanWorldListener::worldDetected, this, &MultiplayerSessionController::onLanWorld);
    QString problem;
    if (!m_listener->start(LanDiscovery::multicastPort(), &problem)) appendLog(problem);
    m_lanTimer->start();
    bindSource(HostSource::LanWorld, 0, {});
}

bool MultiplayerSessionController::selectLanWorld(quint16 port, QString *problem) {
    for (const LanWorld &world : std::as_const(m_worlds)) {
        if (world.port != port) continue;
        bindSource(HostSource::LanWorld, port, QString(world.worldName));
        return true;
    }
    return fail(problem, tr("该局域网世界已关闭。"));
}

bool MultiplayerSessionController::bindManualPort(quint16 port, QString *problem) {
    return bindPort(HostSource::Port, port, problem);
}

bool MultiplayerSessionController::bindLocalServer(quint16 port, QString *problem) {
    return bindPort(HostSource::Server, port, problem);
}

bool MultiplayerSessionController::bindPort(HostSource source, quint16 port, QString *problem) {
    if (port < 1024) return fail(problem, tr("端口应为 1024–65535 之间的整数。"));
    if (m_room.role != SessionRole::Host || !sessionLive()) {
        return fail(problem, tr("当前没有正在运行的房间。"));
    }
    stopLan();
    bindSource(source, port, {});
    return true;
}

bool MultiplayerSessionController::setHostGame(const GameInfo &game, QString *problem) {
    if (m_room.role != SessionRole::Host || !sessionLive()) {
        return fail(problem, tr("当前没有正在运行的房间。"));
    }
    m_room.game = game;
    // 报错后重试沿用最后一次建房时的游戏信息。
    m_lastHost.game = game;
    shareRoom();
    emit roomInfoUpdated(m_room);
    return true;
}

void MultiplayerSessionController::bindSource(HostSource source, quint16 port, const QString &worldName) {
    m_room.source = source;
    m_room.players = {};
    m_room.gamePort = port;
    m_room.worldName = worldName;
    m_room.hostReady = port != 0;
    // 报错后重试沿用最后一次选的来源。
    m_lastHost.source = source;
    m_lastHost.port = source == HostSource::LanWorld ? 0 : port;
    m_manager->setServerPort(port);
    shareRoom();
    settleHost();
    emit roomInfoUpdated(m_room);
    if (source == HostSource::LanWorld) return;
    m_portMisses = 0;
    m_portTimer->start();
    probePort();
}

void MultiplayerSessionController::probePort() {
    const quint16 port = m_room.gamePort;
    const auto generation = m_portGeneration;
    const auto record = [this](bool up) {
        m_portMisses = up ? 0 : m_portMisses + 1;
        if (up) setHostReady(true);
        else if (m_portMisses >= kPortMisses) setHostReady(false);
    };
    if (m_room.source == HostSource::Server) {
        // 一次状态请求兼做端口探测。切换来源后，即使端口相同也不能沿用上一轮的回复。
        if (m_queryingServer) return;
        m_queryingServer = true;
        auto *query = new QFutureWatcher<ServerPing::Status>(this);
        connect(query, &QFutureWatcherBase::finished, this, [this, query, generation, record] {
            query->deleteLater();
            if (generation != m_portGeneration) return;
            m_queryingServer = false;
            const auto result = query->result();
            const auto players = ServerPopulation::fromSample(result.playersOnline, result.playersMax,
                                                                result.samplePlayers);
            const bool changed = players != m_room.players;
            m_room.players = players;
            m_peakServerPlayers = qMax(m_peakServerPlayers, players.online);
            record(result.connected);
            if (!changed || generation != m_portGeneration) return;
            shareRoom();
            emit roomInfoUpdated(m_room);
        });
        query->setFuture(QtConcurrent::run([port] {
            return ServerPing::ping(QStringLiteral("127.0.0.1:%1").arg(port));
        }));
        return;
    }
    // 指定端口可能使用其他协议，只连接，不发数据。
    auto *socket = new QTcpSocket(this);
    const auto finish = [this, socket, generation, record](bool up) {
        socket->disconnect(this);
        socket->abort();
        socket->deleteLater();
        if (generation == m_portGeneration) record(up);
    };
    connect(socket, &QTcpSocket::connected, this, [finish] { finish(true); });
    connect(socket, &QTcpSocket::errorOccurred, this, [finish] { finish(false); });
    socket->connectToHost(QHostAddress::LocalHost, port);
}

void MultiplayerSessionController::setHostReady(bool ready) {
    if (std::exchange(m_room.hostReady, ready) == ready) return;
    m_manager->setServerPort(ready ? m_room.gamePort : 0);
    emit roomInfoUpdated(m_room);
}

void MultiplayerSessionController::shareRoom() {
    SharedRoom room;
    room.roomName = m_room.roomName;
    room.worldName = m_room.worldName;
    room.hostName = m_room.hostName;
    room.game = m_room.game;
    if (m_room.source == HostSource::Server) room.players = m_room.players;
    m_manager->setSharedRoom(room);
}

void MultiplayerSessionController::prepareHostNetwork(const QString &stage) {
    // 换邀请码会换网络，旧网络上见过的节点和本机地址都不能沿用。
    m_networkUp = false;
    m_nodeSeen = false;
    m_ownIps.clear();
    m_hostPrepareStage = stage;
    m_nodeTimer->start();
    enter(SessionState::HostPreparing, ConnectStep::HostPrepareNetwork);
}

void MultiplayerSessionController::settleHost() {
    // 没连上任何节点时停在准备网络：邀请码已经生成，但别人找不到这里。
    if (m_room.role != SessionRole::Host || !m_networkUp || !m_nodeSeen || !sessionLive()) return;
    if (m_room.gamePort != 0) {
        const bool first = !m_room.startedAt.isValid();
        enterActive(SessionState::HostActive, ConnectStep::HostReady);
        if (first) emit roomInfoUpdated(m_room);
        return;
    }
    stopReconnect();
    enter(SessionState::HostScanning, ConnectStep::HostWaitWorld);
}

void MultiplayerSessionController::onLanWorld(const LanWorld &world) {
    if (!m_lanTimer->isActive() || world.port == 0) return;
    if (m_worlds.isEmpty()) m_firstWorldClock.start();
    auto it = std::lower_bound(m_worlds.begin(), m_worlds.end(), world.port,
                               [](const LanWorld &item, quint16 port) { return item.port < port; });
    const bool known = it != m_worlds.end() && it->port == world.port;
    const bool changed = !known || it->motd != world.motd;
    if (known) *it = world;
    else m_worlds.insert(it, world);
    if (!changed) return;
    if (m_room.gamePort == world.port && m_room.worldName != world.worldName) {
        m_room.worldName = world.worldName;
        shareRoom();
        emit roomInfoUpdated(m_room);
    }
    emit lanWorldsUpdated(m_worlds);
}

void MultiplayerSessionController::onLanTick() {
    const QDateTime deadline = QDateTime::currentDateTimeUtc().addSecs(-kLanLostSeconds);
    const bool removed =
        m_worlds.removeIf([&deadline](const LanWorld &world) { return world.detectedAt < deadline; }) > 0;
    const bool boundLost =
        m_room.gamePort != 0 && std::none_of(m_worlds.cbegin(), m_worlds.cend(), [this](const LanWorld &world) {
            return world.port == m_room.gamePort;
        });
    if (removed) emit lanWorldsUpdated(m_worlds);
    if (boundLost) {
        if (loadConfig().autoCloseOnGameExit) {
            endSession(EndReason::GameExited);
            return;
        }
        bindSource(HostSource::LanWorld, 0, {});
    }
    if (m_room.gamePort == 0 && m_worlds.size() == 1 && m_firstWorldClock.elapsed() >= kLanSettleMs) {
        selectLanWorld(m_worlds.constFirst().port);
    }
}

bool MultiplayerSessionController::resetInviteCode(QString *problem) {
    if (state() != SessionState::HostScanning && state() != SessionState::HostActive) {
        return fail(problem, tr("当前没有正在运行的房间。"));
    }
    // U/ 码就是网络名 + 密钥，换码等于换网络：重启引擎，旧码立刻失效，已连成员断开。
    const QScopedValueRollback guard(m_startingEngine, true);
    m_networkUp = false;
    m_manager->stop(GuestAccess::Reset);
    QString reason;
    const QString code = m_manager->resetInvite(m_roomId, &reason);
    m_manager->setServerPort(m_room.hostReady ? m_room.gamePort : 0);  // stop() 会清掉端口
    if (code.isEmpty()) {
        raiseError(MultiplayerErrorCode::Unknown, QStringLiteral("reset"),
                   reason.isEmpty() ? tr("重置邀请码失败") : reason);
        return true;
    }
    m_room.inviteCode = code;
    m_members = {selfMember()};
    clearRequests();
    prepareHostNetwork(QStringLiteral("reset"));
    if (!m_manager->start(m_roomId, &reason)) {
        raiseError(engineFailureCode(), QStringLiteral("reset"),
                   reason.isEmpty() ? tr("重置邀请码失败") : reason);
        return true;
    }
    shareRoom();
    // 进入 HostPreparing 时页面会清空列表，仍在监听的局域网世界要补回去。
    if (!m_worlds.isEmpty()) emit lanWorldsUpdated(m_worlds);
    emit roomInfoUpdated(m_room);
    emit membersUpdated(m_members);
    return true;
}

void MultiplayerSessionController::respondJoinRequest(const QString &requestId, bool approve) {
    const auto removed =
        m_requests.removeIf([&requestId](const JoinRequest &request) { return request.id == requestId; });
    if (removed > 0) m_manager->respondJoinRequest(requestId, approve);
}

void MultiplayerSessionController::kickPeer(const QString &memberId) {
    for (const MemberInfo &member : QList<MemberInfo>(m_members)) {
        if (member.id == memberId && !member.isSelf) m_manager->kickPeer(member.virtualIp);
    }
}

void MultiplayerSessionController::banPeer(const QString &memberId) {
    for (const MemberInfo &member : QList<MemberInfo>(m_members)) {
        if (member.id == memberId && !member.isSelf) m_manager->banPeer(member.virtualIp);
    }
}

void MultiplayerSessionController::closeRoom() {
    if (m_room.role == SessionRole::Host) endSession(EndReason::HostClosedBySelf);
}

void MultiplayerSessionController::onJoinRequest(const QString &requestId, const QString &displayName) {
    if (!sessionLive()) return;
    JoinRequest request;
    request.id = requestId;
    request.name = displayName;
    request.requestedAt = QDateTime::currentDateTimeUtc();
    m_requests.append(request);
    emit joinRequestReceived(request);
}

void MultiplayerSessionController::onJoinRequestExpired(const QString &requestId) {
    const auto removed =
        m_requests.removeIf([&requestId](const JoinRequest &request) { return request.id == requestId; });
    if (removed > 0) emit joinRequestExpired(requestId);
}

// ---------------------------------------------------------------------------
// 加入
// ---------------------------------------------------------------------------

bool MultiplayerSessionController::isInviteCodeValid(const QString &inviteCode, QString *problem) {
    return ScaffoldingCode::validate(inviteCode, problem);
}

bool MultiplayerSessionController::joinRoom(const QString &inviteCode, const QString &playerName,
                                            QString *problem) {
    if (!isInviteCodeValid(inviteCode, problem)) return false;
    const QString name = playerName.trimmed();
    if (name.isEmpty()) return fail(problem, tr("玩家名不能为空。"));
    if (!canStartSession(problem)) return false;
    m_manager->setPlayerName(name);
    const RoomRecord room = m_manager->joinByInvite(inviteCode, problem);
    if (room.roomId.isEmpty()) return false;

    m_lastJoinCode = room.inviteCode;
    beginSession(SessionRole::Guest, name);
    m_roomId = room.roomId;
    m_room.inviteCode = room.inviteCode;
    // 邀请码在进来之前就验完了，直接从第 2 步开始。
    enter(SessionState::GuestConnecting, ConnectStep::GuestPrepareEnvironment);
    emit roomInfoUpdated(m_room);
    emit membersUpdated(m_members);

    m_manager->setGameLocalPort(freeLocalPort(0));
    m_joinTimer->start();
    QString reason;
    const QScopedValueRollback guard(m_startingEngine, true);
    if (!m_manager->start(m_roomId, &reason)) {
        raiseError(engineFailureCode(), QStringLiteral("join"), reason);
    }
    return true;
}

void MultiplayerSessionController::leaveRoom() {
    if (m_room.role == SessionRole::Guest) endSession(EndReason::LeftBySelf);
}

void MultiplayerSessionController::setAwaitingApproval(bool awaiting) {
    if (std::exchange(m_room.awaitingApproval, awaiting) != awaiting) emit roomInfoUpdated(m_room);
}

void MultiplayerSessionController::onJoinTimeout() {
    if (state() != SessionState::GuestConnecting) return;
    if (m_hostSeen) {
        raiseError(MultiplayerErrorCode::DirectConnectFailed, QStringLiteral("join"),
                   tr("已找到房主，但双方网络无法直连"));
        return;
    }
    // 节点表里一行都没有：引擎一个发现节点都没连上，找不到房主是必然的，不能算房主不在。
    if (m_manager->snapshot().peers.isEmpty()) {
        raiseError(MultiplayerErrorCode::RelayUnreachable, QStringLiteral("join"), tr("30 秒内未连上任何发现节点"));
        return;
    }
    raiseError(MultiplayerErrorCode::HostNotFound, QStringLiteral("join"), tr("30 秒内未找到房主"));
}

void MultiplayerSessionController::onHostNodeTimeout() {
    if (m_room.role != SessionRole::Host || state() != SessionState::HostPreparing || m_nodeSeen) return;
    raiseError(MultiplayerErrorCode::RelayUnreachable, m_hostPrepareStage, tr("30 秒内未连上任何发现节点"));
}

void MultiplayerSessionController::onGuestAccess(GuestAccess access) {
    if (m_room.role != SessionRole::Guest || !sessionLive()) return;
    m_joinTimer->stop();
    switch (access) {
    case GuestAccess::Pending:
        // 等多久由房主决定，不计时，也不算重连失败。
        m_reconnectTimer->stop();
        setAwaitingApproval(true);
        return;
    case GuestAccess::Member:
        m_reconnectTimer->stop();  // 房主已经应答，剩下的只是等它的世界
        setAwaitingApproval(false);
        if (state() == SessionState::GuestConnecting) {
            enter(SessionState::GuestConnecting, ConnectStep::GuestFetchWorld);
        }
        return;
    case GuestAccess::Rejected:
        raiseError(MultiplayerErrorCode::JoinRejected, QStringLiteral("join"), tr("房主拒绝了加入申请"));
        return;
    case GuestAccess::Full:
        raiseError(MultiplayerErrorCode::RoomFull, QStringLiteral("join"), tr("房间人数已满"));
        return;
    case GuestAccess::Banned:
        if (m_room.startedAt.isValid()) {
            endSession(EndReason::Banned);
        } else {
            raiseError(MultiplayerErrorCode::JoinBanned, QStringLiteral("join"), tr("房主已禁止此设备加入本房间"));
        }
        return;
    case GuestAccess::Kicked:
        endSession(EndReason::Kicked);
        return;
    case GuestAccess::Closed:
        endSession(EndReason::HostClosed);
        return;
    case GuestAccess::Reset:
        endSession(EndReason::InviteReset);
        return;
    }
}

void MultiplayerSessionController::onGuestRoom(const SharedRoom &room) {
    if (m_room.role != SessionRole::Guest || !sessionLive()) return;
    const RoomInfo previous = m_room;
    m_room.roomName = room.roomName;
    m_room.worldName = room.worldName;
    m_room.hostName = room.hostName;
    m_room.game = room.game;
    m_room.hostReady = room.ready;
    m_room.source = room.players ? HostSource::Server : HostSource::LanWorld;
    m_room.players = room.players.value_or(ServerPopulation{});
    m_peakServerPlayers = qMax(m_peakServerPlayers, m_room.players.online);
    m_guestListKnown = room.complete;
    m_guestList = room.members;
    refreshBeacon();
    // 房主恢复了但世界还没开：房间已经接上，游戏端口等它开了世界再给。
    if (state() == SessionState::Reconnecting && !room.ready) {
        enterActive(SessionState::GuestActive, ConnectStep::GuestFetchWorld);
    }
    const auto same = [](const RoomInfo &left, const RoomInfo &right) {
        return left.roomName == right.roomName && left.worldName == right.worldName &&
               left.hostName == right.hostName && left.lanAnnounced == right.lanAnnounced &&
               left.hostReady == right.hostReady && left.source == right.source && left.players == right.players &&
               left.game.mcVersion == right.game.mcVersion && left.game.loader == right.game.loader &&
               left.game.loaderVersion == right.game.loaderVersion &&
               left.game.instanceName == right.game.instanceName;
    };
    if (!same(previous, m_room)) emit roomInfoUpdated(m_room);
    updateMembers();
}

void MultiplayerSessionController::onGuestHostLost() {
    if (m_room.role != SessionRole::Guest || !sessionLive()) return;
    if (state() == SessionState::GuestConnecting) {
        // 等批准或等世界时房主没了：回到找房主那一步重新计时。
        setAwaitingApproval(false);
        m_hostSeen = false;
        enter(SessionState::GuestConnecting, ConnectStep::GuestConnectHost);
        m_joinTimer->start();
        return;
    }
    if (state() == SessionState::GuestActive) {
        startReconnect(tr("与房主的连接中断"));
    } else if (!m_reconnectTimer->isActive()) {
        // 重连中应答过一次（在等批准或等世界）又断了：接着重连。
        setAwaitingApproval(false);
        reconnectAttemptFailed(tr("与房主的连接中断"), MultiplayerErrorCode::HandshakeTimeout);
    }
}

void MultiplayerSessionController::onGuestHostResolved(const QString &hostAddress, quint16 serverPort) {
    if (m_room.role != SessionRole::Guest || !sessionLive() || hostAddress.isEmpty() || serverPort == 0) {
        return;
    }
    m_hostIp = hostAddress;
    m_hostGamePort = serverPort;
    // 重连、房主换端口都沿用原来的本机端口，游戏里存的地址不用改。
    if (m_manager->gameLocalPort() == 0) m_manager->setGameLocalPort(freeLocalPort(0));
    mapGame(m_manager->gameLocalPort());
}

quint16 MultiplayerSessionController::freeLocalPort(int first) const {
    const auto [begin, end] = loadConfig().localPortRange();
    for (int port = qMax<int>(first, begin); port <= end; ++port) {
        if (LocalGamePort::isFree(static_cast<quint16>(port))) return static_cast<quint16>(port);
    }
    return 0;
}

void MultiplayerSessionController::mapGame(quint16 localPort) {
    if (localPort == 0) {
        raiseError(MultiplayerErrorCode::PortInUse, QStringLiteral("map"),
                   tr("本地端口范围内没有空闲端口"));
        return;
    }
    const quint16 hostPort = m_hostGamePort;
    m_manager->mapGamePort(m_hostIp, hostPort, localPort,
                           [this, hostPort, localPort](bool ok, const QString &problem) {
        // 等结果期间房主又换了端口：那一次会自己走完。
        if (m_room.role != SessionRole::Guest || !sessionLive() || hostPort != m_hostGamePort) return;
        if (ok) {
            enterGuestActive(localPort);
            return;
        }
        appendLog(tr("端口 %1 映射失败：%2").arg(localPort).arg(problem));
        // 端口被别的程序占了：往后找一个。
        const quint16 next = freeLocalPort(localPort + 1);
        m_manager->setGameLocalPort(next);
        mapGame(next);
    });
}

void MultiplayerSessionController::enterGuestActive(quint16 localPort) {
    m_room.localAddress = QStringLiteral("127.0.0.1:%1").arg(localPort);
    refreshBeacon();
    enterActive(SessionState::GuestActive, ConnectStep::GuestFetchWorld);
    emit roomInfoUpdated(m_room);
    updateMembers();
}

void MultiplayerSessionController::setBroadcastWorldName(bool enabled) {
    m_broadcastWorldName = enabled;
    if (m_room.role == SessionRole::Guest && sessionLive()) refreshBeacon();
}

void MultiplayerSessionController::refreshBeacon() {
    const quint16 localPort = m_room.localAddress.section(QLatin1Char(':'), 1).toUShort();
    const QString name = m_broadcastWorldName && !m_room.worldName.isEmpty()
                             ? m_room.worldName : tr("WTFML 联机房间");
    if (localPort == 0 || !m_room.hostReady) {
        stopBeacon();
        return;
    }
    if (m_beacon == nullptr) m_beacon = new LanWorldBeacon(this);
    if (m_beacon->isActive() && m_beacon->port() == localPort && m_beacon->motd() == name) return;
    QString problem;
    m_room.lanAnnounced = m_beacon->start(localPort, name, &problem);
    if (!m_room.lanAnnounced) appendLog(tr("无法广播局域网世界：%1").arg(problem));
}

// ---------------------------------------------------------------------------
// 引擎事件
// ---------------------------------------------------------------------------

void MultiplayerSessionController::onSnapshot(const NetworkSnapshot &snapshot) {
    // 启动、重启和停止期间的快照没有节点，保留上一份成员；失败走 onManagerFailed。
    if (!sessionLive() || !isOnlineState(snapshot.state)) return;
    m_networkUp = true;
    if (m_room.role == SessionRole::Host) {
        // 节点表里出现过节点才算连上了发现节点；第一次看到就停掉等待时限。
        if (!snapshot.peers.isEmpty() && !std::exchange(m_nodeSeen, true)) m_nodeTimer->stop();
        settleHost();
    } else if (state() == SessionState::GuestConnecting) {
        if (m_step == ConnectStep::GuestPrepareEnvironment) {
            enter(SessionState::GuestConnecting, ConnectStep::GuestConnectHost);
        }
        quint16 centerPort = 0;
        const bool here = std::any_of(snapshot.peers.cbegin(), snapshot.peers.cend(), [&centerPort](const PeerInfo &peer) {
            return ScaffoldingCode::centerPortFromHostname(peer.hostname, &centerPort);
        });
        if (here && !std::exchange(m_hostSeen, true) && m_joinTimer->isActive()) m_joinTimer->start();
    }
    updateMembers();
}

MemberInfo MultiplayerSessionController::selfMember() const {
    MemberInfo self;
    self.id = QStringLiteral("self");
    self.name = m_playerName;
    self.isSelf = true;
    self.isHost = m_room.role == SessionRole::Host;
    self.link = LinkMode::Self;
    return self;
}

void MultiplayerSessionController::updateMembers() {
    if (!sessionLive() || !m_networkUp) return;
    // 重连期间引擎可能还列着房主，成员保持「断开」，直到真正恢复。
    if (state() == SessionState::Reconnecting) return;
    const NetworkSnapshot snapshot = m_manager->snapshot();
    const bool host = m_room.role == SessionRole::Host;
    if (!snapshot.localVirtualIp.isEmpty()) m_ownIps.insert(snapshot.localVirtualIp);
    // 谁算成员：房主看已放行的信息连接；房客看房主给的名单，陶瓦房主没有名单就列出所有节点。
    const QHash<QString, QString> names = host ? m_manager->guests() : m_guestList;
    QHash<QString, QString> missing = names;
    QList<MemberInfo> members;
    for (const PeerInfo &peer : snapshot.peers) {
        quint16 centerPort = 0;
        const bool isHost = !host && ScaffoldingCode::centerPortFromHostname(peer.hostname, &centerPort);
        if (peer.virtualIp.isEmpty()) continue;
        if (!isHost && !names.contains(peer.virtualIp) &&
            (host || m_guestListKnown || state() != SessionState::GuestActive)) {
            continue;
        }
        missing.remove(peer.virtualIp);
        MemberInfo member;
        member.id = peer.virtualIp;
        member.virtualIp = peer.virtualIp;
        member.isHost = isHost;
        member.name = isHost ? m_room.hostName : names.value(peer.virtualIp);
        // 引擎固定只走直连：它报的 relay 只表示有路由，数据过不去，按还没连通算。
        member.link = peer.state == PeerState::P2p ? LinkMode::Direct : LinkMode::Connecting;
        if (member.link == LinkMode::Direct) member.latencyMs = peer.latencyMs;  // 没连通时引擎给的是占位值
        member.natType = peer.natType;
        // 对方引擎重启后，旧节点还会在表里挂几秒，两行是同一个人：留连通的那一行。
        const auto same = std::find_if(members.begin(), members.end(), [&member](const MemberInfo &other) {
            return other.id == member.id;
        });
        if (same == members.end()) members.append(member);
        else if (member.link == LinkMode::Direct) *same = member;
    }
    for (auto it = missing.cbegin(); it != missing.cend(); ++it) {
        if (m_ownIps.contains(it.key())) continue;
        MemberInfo member;
        member.id = it.key();
        member.virtualIp = it.key();
        member.name = it.value();
        members.append(member);
    }
    // 房主的引擎停了，节点表里暂时没有它：断线还没判定之前，名单里先留着。
    const auto isHost = [](const MemberInfo &member) { return member.isHost; };
    if (!host && std::none_of(members.cbegin(), members.cend(), isHost)) {
        const auto known = std::find_if(m_members.cbegin(), m_members.cend(), isHost);
        if (known != m_members.cend()) {
            members.append(*known);
            members.last().link = LinkMode::Connecting;
            members.last().latencyMs = -1;
        }
    }
    // 引擎每次给的顺序不固定，排好免得列表跳动：房主在前，其余按虚拟 IP。
    std::sort(members.begin(), members.end(), [](const MemberInfo &left, const MemberInfo &right) {
        if (left.isHost != right.isHost) return left.isHost;
        return QHostAddress(left.virtualIp).toIPv4Address() < QHostAddress(right.virtualIp).toIPv4Address();
    });
    MemberInfo self = selfMember();
    self.virtualIp = snapshot.localVirtualIp;
    self.natType = snapshot.localNatType;
    members.prepend(self);
    m_members = members;
    m_peakMembers = qMax(m_peakMembers, static_cast<int>(members.size()));
    emit membersUpdated(m_members);
}

void MultiplayerSessionController::onManagerFailed(const QString &reason) {
    if (m_startingEngine || !sessionLive()) return;
    m_networkUp = false;
    switch (state()) {
    case SessionState::HostPreparing:
        raiseError(engineFailureCode(), m_hostPrepareStage, reason);
        break;
    case SessionState::GuestConnecting:
        raiseError(engineFailureCode(), QStringLiteral("join"), reason);
        break;
    case SessionState::Reconnecting:
        if (m_reconnectWaiting) reconnectAttemptFailed(reason, engineFailureCode());
        break;
    default:
        startReconnect(reason);
        break;
    }
}

// ---------------------------------------------------------------------------
// 重连、重试与返回
// ---------------------------------------------------------------------------

void MultiplayerSessionController::setReconnectPolicy(int maxAttempts, int baseDelayMs) {
    m_maxReconnect = qBound(1, maxAttempts, 20);
    m_reconnectBaseDelayMs = qBound(50, baseDelayMs, 30000);
}

void MultiplayerSessionController::startReconnect(const QString &reason) {
    for (MemberInfo &member : m_members) {
        if (member.isSelf) continue;
        member.link = LinkMode::Disconnected;
        member.latencyMs = -1;
    }
    scheduleReconnect(reason);
    emit membersUpdated(m_members);
}

void MultiplayerSessionController::scheduleReconnect(const QString &reason) {
    ++m_reconnectAttempt;
    m_reconnectReason = reason;
    const int delay = qMin(30000, m_reconnectBaseDelayMs * (1 << qMin(m_reconnectAttempt - 1, 5)));
    m_reconnectTimer->start(delay);
    enter(SessionState::Reconnecting, m_step);
    emit reconnectProgress(m_reconnectAttempt, m_maxReconnect, delay, reason);
}

void MultiplayerSessionController::reconnectAttemptFailed(const QString &reason, MultiplayerErrorCode code) {
    m_reconnectWaiting = false;
    if (m_reconnectAttempt >= m_maxReconnect) {
        raiseError(code, QStringLiteral("reconnect"), reason);
        return;
    }
    scheduleReconnect(reason);
}

void MultiplayerSessionController::tryReconnect() {
    m_reconnectTimer->stop();
    emit reconnectProgress(m_reconnectAttempt, m_maxReconnect, 0, m_reconnectReason);
    if (m_room.role == SessionRole::Guest && m_reconnectAttempt <= kRedialAttempts && m_manager->running()) {
        m_manager->retryGuestInfo();
        m_reconnectWaiting = true;
        m_reconnectTimer->start(kReconnectWaitMs);
        return;
    }
    QString reason;
    bool ok = false;
    {
        const QScopedValueRollback guard(m_startingEngine, true);
        ok = m_manager->restart(&reason) || m_manager->start(m_roomId, &reason);
    }
    if (!ok) {
        reconnectAttemptFailed(reason.isEmpty() ? tr("重连失败") : reason, engineFailureCode());
        return;
    }
    m_reconnectWaiting = true;
    m_reconnectTimer->start(kReconnectWaitMs);
}

void MultiplayerSessionController::stopReconnect() {
    m_reconnectWaiting = false;
    m_reconnectAttempt = 0;
    m_reconnectTimer->stop();
}

void MultiplayerSessionController::onReconnectTimeout() {
    if (state() != SessionState::Reconnecting) return;
    if (m_reconnectWaiting) {
        reconnectAttemptFailed(tr("重新连接超时"),
                               m_room.role == SessionRole::Guest ? MultiplayerErrorCode::HandshakeTimeout
                                                                 : MultiplayerErrorCode::RelayUnreachable);
    } else {
        tryReconnect();
    }
}

void MultiplayerSessionController::reconnectNow() {
    if (state() == SessionState::Reconnecting && !m_reconnectWaiting) tryReconnect();
}

bool MultiplayerSessionController::retry(QString *problem) {
    if (state() != SessionState::Error) return fail(problem, tr("当前没有可重试的操作。"));
    if (m_room.role == SessionRole::Guest) return joinRoom(m_lastJoinCode, QString(m_playerName), problem);
    return createHostRoom(HostRoomRequest(m_lastHost), problem);
}

void MultiplayerSessionController::resetToIdle() {
    switch (state()) {
    case SessionState::HostPreparing:
    case SessionState::HostScanning:
    case SessionState::GuestConnecting:
    case SessionState::Error:
    case SessionState::Ended:
        clearSession();
        enter(SessionState::Idle, ConnectStep::None);
        m_manager->stop();
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// 检测与诊断
// ---------------------------------------------------------------------------

void MultiplayerSessionController::probeNetwork() {
    if (m_probe) return;
    auto *probe = new QObject(this);
    m_probe = probe;
    const auto finish = [this, probe](bool available) {
        if (m_probe != probe) return;
        m_probe = nullptr;
        probe->deleteLater();
        emit networkProbeUpdated(available);
    };
    for (const QString &node : loadConfig().discoveryNodes()) {
        const QUrl url(node);
        auto *socket = new QTcpSocket(probe);
        connect(socket, &QTcpSocket::connected, probe, [finish] { finish(true); });
        socket->connectToHost(url.host(), static_cast<quint16>(
                                              url.port(url.scheme() == QStringLiteral("http") ? 80 : 443)));
    }
    QTimer::singleShot(kProbeTimeoutMs, probe, [finish] { finish(false); });
}

QString MultiplayerSessionController::diagnosticsSummary() const {
    const NetworkSnapshot snapshot = m_manager->snapshot();
    const QString scope = m_logStartedAt.isValid()
                              ? tr("单个房间，从 %1 至 %2")
                                    .arg(m_logStartedAt.toString(Qt::ISODate),
                                         QDateTime::currentDateTimeUtc().toString(Qt::ISODate))
                              : tr("未进入房间，生成于 %1").arg(QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    QString summary;
    summary += QStringLiteral("WTFML · %1\n").arg(scope);
    summary += QStringLiteral("state=%1 role=%2 error=%3 engine=easytier version=%4\n")
                   .arg(SessionStateMachine::stateKey(state()), roleKey(m_room.role),
                        SessionStateMachine::errorKey(m_error.code), checkCoreStatus().version);
    summary += QStringLiteral("gamePort=%1 members=%2 p2p=%3 relay=%4 nodes=%5\n")
                   .arg(m_room.gamePort)
                   .arg(m_members.size())
                   .arg(snapshot.p2pPeers)
                   .arg(snapshot.relayActive ? QStringLiteral("yes") : QStringLiteral("no"))
                   .arg(snapshot.peers.size());
    summary += QStringLiteral("address=%1\n").arg(m_room.localAddress);
    for (const MemberInfo &member : m_members) {
        if (!member.natType.isEmpty()) {
            summary += QStringLiteral("nat=%1(%2)\n").arg(member.virtualIp, member.natType);
        }
    }
    return DiagnosticRedaction::text(masked(summary));
}

QString MultiplayerSessionController::diagnosticDetails() const {
    return diagnosticsSummary() + QStringLiteral("\n--- log ---\n") +
           DiagnosticRedaction::text(masked(m_log.join(QLatin1Char('\n'))));
}

void MultiplayerSessionController::appendLog(const QString &line) {
    if (line.isEmpty()) return;
    m_log.append(masked(line));
    while (m_log.size() > kLogLimit) m_log.removeFirst();
}

QString MultiplayerSessionController::masked(const QString &text) const {
    QString out = text;
    if (!m_room.inviteCode.isEmpty()) out.replace(m_room.inviteCode, QStringLiteral("U/****"));
    // 公网 IPv4 遮盖；本机、虚拟网、私有网段与多播地址保留。
    static const QRegularExpression ipPattern(QStringLiteral("\\b(?:\\d{1,3}\\.){3}\\d{1,3}\\b"));
    QString result;
    qsizetype last = 0;
    auto it = ipPattern.globalMatch(out);
    while (it.hasNext()) {
        const auto match = it.next();
        result += out.mid(last, match.capturedStart() - last);
        const QHostAddress ip(match.captured(0));
        const bool keep = ip.isLoopback() || ip.isPrivateUse() || ip.isLinkLocal() || ip.isMulticast();
        result += keep ? match.captured(0) : QStringLiteral("x.x.x.x");
        last = match.capturedEnd();
    }
    result += out.mid(last);
    return result;
}

MultiplayerErrorCode MultiplayerSessionController::engineFailureCode() const {
    return checkCoreStatus().installed ? MultiplayerErrorCode::CoreStartFailed
                                       : MultiplayerErrorCode::CoreNotFound;
}

bool MultiplayerSessionController::writeDiagnosticLog(const QString &path, const QString &snapshot, QString *problem) {
    QSaveFile file(path);
    const QByteArray bytes = DiagnosticRedaction::text(snapshot).toUtf8();
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
        if (problem) *problem = tr("日志写入失败：%1").arg(file.errorString());
        return false;
    }
    return true;
}

}  // namespace Network
