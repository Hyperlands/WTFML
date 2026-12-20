/**
 * @file EasyTierBackend.cpp
 * @brief EasyTier 进程与 RPC 适配实现。
 */

#include "EasyTierBackend.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>

namespace Network {
namespace {

QString ipv4Only(QString value) {
    const int slash = value.indexOf(QLatin1Char('/'));
    if (slash >= 0) value = value.left(slash);
    value = value.trimmed();
    QHostAddress address;
    return address.setAddress(value) && address.protocol() == QAbstractSocket::IPv4Protocol ? value : QString();
}

QString readString(const QJsonObject &object, const QStringList &keys) {
    for (const QString &key : keys) {
        const QJsonValue value = object.value(key);
        if (value.isString() && !value.toString().trimmed().isEmpty()) return value.toString().trimmed();
    }
    return {};
}

bool readBool(const QJsonObject &object, const QStringList &keys) {
    for (const QString &key : keys) {
        const QJsonValue value = object.value(key);
        if (value.isBool()) return value.toBool();
        if (value.isDouble()) return value.toInt() != 0;
    }
    return false;
}

}  // namespace

EasyTierBackend::EasyTierBackend(QObject *parent) : NetworkBackend(parent) {
    m_snapshot.engine = EngineKind::EasyTier;
    m_monitor.reset(RoomState::Stopped, QCoreApplication::translate("Network", "尚未启动"));

    m_pollTimer.setInterval(m_options.pollIntervalMs);
    connect(&m_pollTimer, &QTimer::timeout, this, &EasyTierBackend::poll);
    connect(&m_process, &QProcess::finished, this, &EasyTierBackend::onProcessFinished);
    connect(&m_process, &QProcess::errorOccurred, this, &EasyTierBackend::onProcessError);
    connect(&m_process, &QProcess::readyReadStandardOutput, this, [this] {
        emitLog(QString::fromLocal8Bit(m_process.readAllStandardOutput()));
    });
    connect(&m_process, &QProcess::readyReadStandardError, this, [this] {
        emitLog(QString::fromLocal8Bit(m_process.readAllStandardError()));
    });
    connect(&m_cliProbe, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            &EasyTierBackend::onCliProbeFinished);
    connect(&m_probeGuard, &QTimer::timeout, this, &EasyTierBackend::onProbeTimeout);
}

EasyTierBackend::~EasyTierBackend() { stop(); }

void EasyTierBackend::configure(const EasyTierPaths &paths, const QString &workDir,
                                const EasyTierOptions &options) {
    m_paths = paths;
    m_workDir = workDir;
    m_options = options;
    m_pollTimer.setInterval(options.pollIntervalMs);
}

BackendCapabilities EasyTierBackend::capabilities() const {
    BackendCapabilities capabilities;
    capabilities.peerList = true;
    capabilities.relayDetection = true;
    capabilities.p2pOnlyMode = true;
    return capabilities;
}

bool EasyTierBackend::processRunning() const {
    return m_process.state() != QProcess::NotRunning;
}

bool EasyTierBackend::start(const RoomConfig &room, QString *problem) {
    if (processRunning()) {
        if (problem) *problem = QCoreApplication::translate("Network", "已经有一个联机引擎在运行");
        return false;
    }
    if (m_paths.coreBinary.isEmpty() || !QFileInfo(m_paths.coreBinary).isFile()) {
        if (problem) *problem = QCoreApplication::translate("Network", "找不到 EasyTier 程序：%1").arg(m_paths.coreBinary);
        return false;
    }
    if (m_workDir.isEmpty() || !QDir().mkpath(m_workDir)) {
        if (problem) *problem = QCoreApplication::translate("Network", "联机运行时目录不可用：%1").arg(m_workDir);
        return false;
    }
    const quint16 rpcPort = NetworkSecurityPolicy::pickLoopbackPort(problem);
    if (rpcPort == 0) return false;
    const quint16 listenPort = NetworkSecurityPolicy::pickUdpPort(problem);
    if (listenPort == 0) return false;

    m_room = room;
    m_stopping = false;
    m_rpcDeadline.start();
    m_binding = RuntimeBinding{};
    m_binding.rpcHost = QStringLiteral("127.0.0.1");
    m_binding.rpcPort = rpcPort;
    m_binding.rpcToken = NetworkSecurityPolicy::newRpcToken();
    m_binding.workDir = m_workDir;
    m_binding.startedAt = QDateTime::currentDateTimeUtc();
    rememberSecrets(room);

    m_snapshot = NetworkSnapshot{};
    m_snapshot.engine = EngineKind::EasyTier;
    m_snapshot.processRunning = false;
    m_monitor.reset(RoomState::Starting, QCoreApplication::translate("Network", "正在启动联机引擎"));

    if (!writeConfigFile(room, listenPort, problem)) {
        publish(RoomState::Failed, problem ? *problem : QCoreApplication::translate("Network", "房间配置写入失败"));
        return false;
    }

    QStringList arguments;
    arguments << QStringLiteral("-c") << m_configPath;
    arguments << NetworkSecurityPolicy::easyTierArguments(room, m_options.policy);
    m_process.setProgram(m_paths.coreBinary);
    m_process.setArguments(arguments);
    m_process.setWorkingDirectory(m_workDir);
    m_process.setProcessChannelMode(QProcess::SeparateChannels);
    m_process.start();
    if (!m_process.waitForStarted(m_options.startTimeoutMs)) {
        const QString reason = QCoreApplication::translate("Network", "联机引擎启动超时：%1").arg(m_process.errorString());
        publish(RoomState::Failed, reason);
        if (problem) *problem = reason;
        teardownProcess(m_options.stopTimeoutMs);
        removeConfigFile();
        return false;
    }

    m_binding.pid = m_process.processId();
    m_snapshot.processRunning = true;
    publish(RoomState::Starting, QCoreApplication::translate("Network", "引擎已启动，等本机 RPC 就绪"));
    emitLog(QCoreApplication::translate("Network", "已启动 EasyTier（PID %1，RPC 127.0.0.1:%2）")
                .arg(m_binding.pid)
                .arg(rpcPort));
    m_pollTimer.start();
    poll();
    return true;
}

void EasyTierBackend::stop() {
    if (m_stopping) return;
    m_stopping = true;
    m_pollTimer.stop();
    m_probeGuard.stop();
    m_probeInFlight = false;
    if (m_rpcReply && !m_rpcReply->isFinished()) m_rpcReply->abort();
    m_rpcReply.clear();
    if (m_cliProbe.state() != QProcess::NotRunning) m_cliProbe.kill();
    if (m_snapshot.state != RoomState::Stopped) publish(RoomState::Stopping, QCoreApplication::translate("Network", "正在停止联机引擎"));
    teardownProcess(m_options.stopTimeoutMs);
    removeConfigFile();
    m_binding.rpcToken.clear();
    m_binding.rpcPort = 0;
    m_binding.pid = 0;
    m_snapshot = NetworkSnapshot{};
    m_snapshot.engine = EngineKind::EasyTier;
    m_monitor.reset(RoomState::Stopped, QCoreApplication::translate("Network", "已停止"));
    m_stopping = false;
    publish(RoomState::Stopped, QCoreApplication::translate("Network", "已停止"));
}

void EasyTierBackend::rememberSecrets(const RoomConfig &room) {
    m_secrets.clear();
    if (room.networkSecret.size() >= 8) m_secrets << room.networkSecret;
    if (m_binding.rpcToken.size() >= 8) m_secrets << m_binding.rpcToken;
}

bool EasyTierBackend::writeConfigFile(const RoomConfig &room, quint16 listenPort, QString *problem) {
    m_configPath = QDir(m_workDir).filePath(QStringLiteral("easytier.toml"));
    if (!NetworkSecurityPolicy::secretLooksStrong(room.networkSecret)) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间凭据强度不足，拒绝写入配置");
        return false;
    }
    const QString config = NetworkSecurityPolicy::easyTierConfig(room, m_options.policy, m_binding.rpcPort,
                                                                 listenPort);
    QSaveFile file(m_configPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间配置写入失败：%1").arg(file.errorString());
        return false;
    }
    const QByteArray bytes = config.toUtf8();
    if (file.write(bytes) != bytes.size() || !file.commit()) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间配置写入失败：%1").arg(file.errorString());
        return false;
    }
    // 配置里有房间凭据：只给当前用户读写，不做共享。
    QFile::setPermissions(m_configPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

void EasyTierBackend::removeConfigFile() {
    if (!m_configPath.isEmpty()) {
        QFile::remove(m_configPath);
        m_configPath.clear();
    }
}

void EasyTierBackend::publish(RoomState state, const QString &reason) {
    const bool changed = m_snapshot.state != state;
    m_snapshot.state = state;
    m_snapshot.problem = state == RoomState::Failed ? reason : QString();
    if (changed) {
        m_monitor.transitionTo(state, reason);
        emit stateChanged(state);
    }
    emit snapshotChanged(m_snapshot);
}

void EasyTierBackend::applyObservation(const NetworkObservation &observation) {
    const RoomState next = m_monitor.apply(observation);
    if (next != m_snapshot.state) {
        m_snapshot.state = next;
        m_snapshot.problem = next == RoomState::Failed ? observation.failureReason : QString();
        emit stateChanged(next);
    }
    m_snapshot.rpcReady = observation.rpcReady;
    m_snapshot.networkReady = observation.networkReady;
    m_snapshot.processRunning = observation.processRunning;
    m_snapshot.peerCount = observation.peersOnline;
    m_snapshot.onlinePeers = observation.peersOnline;
    m_snapshot.p2pPeers = observation.peersP2p;
    m_snapshot.relayActive = observation.dataRelay;
    m_snapshot.relay = observation.dataRelay ? RelayUsage::DataRelay : RelayUsage::None;
    emit snapshotChanged(m_snapshot);
}

void EasyTierBackend::poll() {
    if (!processRunning()) return;
    if (m_probeInFlight) return;

    startRpcProbe();
}

void EasyTierBackend::startRpcProbe() {
    if (m_binding.rpcPort == 0) {
        finishProbeFailure(QCoreApplication::translate("Network", "RPC 端口未分配"));
        return;
    }
    m_probeInFlight = true;
    m_probeProblem.clear();
    const QUrl url(QStringLiteral("http://127.0.0.1:%1/api/status").arg(m_binding.rpcPort));
    QNetworkRequest request(url);
    request.setRawHeader("X-WTFML-Token", m_binding.rpcToken.toUtf8());
    request.setTransferTimeout(1500);
    m_rpcReply = m_network.get(request);
    connect(m_rpcReply, &QNetworkReply::finished, this, &EasyTierBackend::onRpcProbeFinished);
}

void EasyTierBackend::onRpcProbeFinished() {
    if (m_stopping) return;
    if (!m_rpcReply) return;
    QNetworkReply *reply = m_rpcReply;
    m_rpcReply.clear();
    const QByteArray body = reply->readAll();
    const auto error = reply->error();
    const QString errorText = reply->errorString();
    reply->deleteLater();
    if (error == QNetworkReply::NoError) {
        QJsonParseError parseError{};
        const QJsonDocument document = QJsonDocument::fromJson(body, &parseError);
        NetworkSnapshot probe = m_snapshot;
        probe.peers.clear();
        probe.localVirtualIp.clear();
        probe.relayActive = false;
        probe.onlinePeers = 0;
        probe.p2pPeers = 0;
        QString problem;
        if (parseError.error == QJsonParseError::NoError && document.isObject() &&
            applyRpcStatus(document.object(), &probe, &problem)) {
            m_probeInFlight = false;
            m_snapshot.localVirtualIp = probe.localVirtualIp;
            m_snapshot.peers = probe.peers;
            NetworkObservation observation;
            observation.processRunning = true;
            observation.rpcReady = true;
            observation.networkReady = !probe.localVirtualIp.isEmpty();
            observation.dataRelay = probe.relayActive;
            observation.peersOnline = probe.onlinePeers;
            observation.peersP2p = probe.p2pPeers;
            applyObservation(observation);
            return;
        }
        m_probeProblem = problem.isEmpty() ? QCoreApplication::translate("Network", "RPC 返回无法识别") : problem;
    } else {
        m_probeProblem = QCoreApplication::translate("Network", "RPC 请求失败：%1").arg(errorText);
    }
    startCliProbe();
}

void EasyTierBackend::startCliProbe() {
    if (m_paths.cliBinary.isEmpty()) {
        finishProbeFailure(m_probeProblem);
        return;
    }
    m_cliProbe.setProgram(m_paths.cliBinary);
    m_cliProbe.setArguments({QStringLiteral("-p"), QStringLiteral("127.0.0.1:%1").arg(m_binding.rpcPort),
                             QStringLiteral("peer")});
    m_cliProbe.start();
    m_probeGuard.start(3000);
}

void EasyTierBackend::onCliProbeFinished(int exitCode, QProcess::ExitStatus status) {
    if (m_stopping) {
        m_probeGuard.stop();
        m_probeInFlight = false;
        return;
    }
    m_probeGuard.stop();
    const QString text = QString::fromLocal8Bit(m_cliProbe.readAllStandardOutput());
    if (status == QProcess::NormalExit && exitCode == 0) {
        const QList<PeerInfo> peers = parsePeerTable(text);
        if (!peers.isEmpty()) {
            NetworkSnapshot probe = m_snapshot;
            probe.peers = peers;
            probe.onlinePeers = 0;
            probe.p2pPeers = 0;
            probe.relayActive = false;
            for (const PeerInfo &peer : peers) {
                if (peer.state == PeerState::Connecting) continue;
                ++probe.onlinePeers;
                if (peer.state == PeerState::P2p) ++probe.p2pPeers;
                if (peer.relayed || peer.state == PeerState::Relay) probe.relayActive = true;
            }
            m_probeInFlight = false;
            NetworkObservation observation;
            observation.processRunning = true;
            observation.rpcReady = true;
            observation.networkReady = !probe.localVirtualIp.isEmpty();
            observation.dataRelay = probe.relayActive;
            observation.peersOnline = probe.onlinePeers;
            observation.peersP2p = probe.p2pPeers;
            m_snapshot.peers = probe.peers;
            applyObservation(observation);
            return;
        }
    }
    finishProbeFailure(m_probeProblem.isEmpty()
                           ? QCoreApplication::translate("Network", "无法读取联机节点状态")
                           : m_probeProblem);
}

void EasyTierBackend::onProbeTimeout() {
    if (m_stopping) return;
    if (m_cliProbe.state() != QProcess::NotRunning) m_cliProbe.kill();
    finishProbeFailure(QCoreApplication::translate("Network", "easytier-cli 查询超时"));
}

void EasyTierBackend::finishProbeFailure(const QString &problem) {
    m_probeGuard.stop();
    m_probeInFlight = false;

    NetworkObservation observation;
    observation.processRunning = true;
    observation.rpcReady = false;

    // RPC 一直没通：超过预算按失败处理，不让界面停在 Starting 不动。
    if (m_rpcDeadline.elapsed() > m_options.rpcTimeoutMs) {
        const QString reason = QCoreApplication::translate("Network", "联机引擎的本机 RPC 未就绪：%1").arg(problem);
        observation.failure = true;
        observation.failureReason = reason;
        m_pollTimer.stop();
        // 收尾期间屏蔽 QProcess 的延迟回调，避免一次故障发出两次失败通知。
        m_stopping = true;
        teardownProcess(m_options.stopTimeoutMs);
        m_stopping = false;
        observation.processRunning = false;
        applyObservation(observation);
        emit failed(reason);
        removeConfigFile();
        return;
    }
    applyObservation(observation);
}

bool EasyTierBackend::probeStatus(NetworkSnapshot *snapshot, QString *problem) {
    QString rpcProblem;
    if (probeRpc(snapshot, &rpcProblem)) return true;
    if (!m_paths.cliBinary.isEmpty() && probeCli(snapshot, problem)) return true;
    if (problem) *problem = rpcProblem;
    return false;
}

bool EasyTierBackend::probeRpc(NetworkSnapshot *snapshot, QString *problem) {
    if (m_binding.rpcPort == 0) {
        if (problem) *problem = QCoreApplication::translate("Network", "RPC 端口未分配");
        return false;
    }
    const QUrl url(QStringLiteral("http://127.0.0.1:%1/api/status").arg(m_binding.rpcPort));
    QNetworkRequest request(url);
    request.setRawHeader("X-WTFML-Token", m_binding.rpcToken.toUtf8());
    request.setTransferTimeout(1500);
    QNetworkReply *reply = m_network.get(request);
    if (!reply->isFinished()) {
        QEventLoop loop;
        QTimer guard;
        guard.setSingleShot(true);
        connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
        guard.start(1500);
        loop.exec();
        if (!reply->isFinished()) reply->abort();
    }
    const QByteArray body = reply->readAll();
    const QNetworkReply::NetworkError error = reply->error();
    const QString errorText = reply->errorString();
    reply->deleteLater();
    if (error != QNetworkReply::NoError) {
        if (problem) *problem = QCoreApplication::translate("Network", "RPC 请求失败：%1").arg(errorText);
        return false;
    }
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(body, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        if (problem) *problem = QCoreApplication::translate("Network", "RPC 返回不是 JSON 对象");
        return false;
    }
    return applyRpcStatus(document.object(), snapshot, problem);
}

bool EasyTierBackend::probeCli(NetworkSnapshot *snapshot, QString *problem) {
    QProcess cli;
    cli.setProgram(m_paths.cliBinary);
    cli.setArguments({QStringLiteral("-p"), QStringLiteral("127.0.0.1:%1").arg(m_binding.rpcPort),
                      QStringLiteral("peer")});
    cli.start();
    if (!cli.waitForStarted(3000) || !cli.waitForFinished(3000)) {
        if (problem) *problem = QCoreApplication::translate("Network", "easytier-cli 查询超时");
        cli.kill();
        return false;
    }
    if (cli.exitCode() != 0) {
        if (problem) *problem = QCoreApplication::translate("Network", "easytier-cli 退出码 %1").arg(cli.exitCode());
        return false;
    }
    const QString text = QString::fromLocal8Bit(cli.readAllStandardOutput());
    const QList<PeerInfo> peers = parsePeerTable(text);
    if (peers.isEmpty()) {
        if (problem) *problem = QCoreApplication::translate("Network", "easytier-cli 没有返回节点");
        return false;
    }
    snapshot->peers = peers;
    for (const PeerInfo &peer : peers) {
        if (peer.state == PeerState::Connecting) continue;
        ++snapshot->onlinePeers;
        if (peer.state == PeerState::P2p) ++snapshot->p2pPeers;
        if (peer.relayed || peer.state == PeerState::Relay) snapshot->relayActive = true;
    }
    return true;
}

void EasyTierBackend::teardownProcess(int timeoutMs) {
    if (!processRunning()) return;
    m_process.terminate();
    if (m_process.waitForFinished(timeoutMs)) return;
    m_process.kill();
    if (m_process.waitForFinished(2000)) return;
#ifdef Q_OS_WIN
    // Qt 的 kill 只打直接子进程；Windows 上再用 taskkill 收子树，参数走数组不经 cmd。
    if (m_binding.pid > 0) {
        QProcess taskkill;
        taskkill.setProgram(QStringLiteral("taskkill"));
        taskkill.setArguments({QStringLiteral("/PID"), QString::number(m_binding.pid),
                               QStringLiteral("/T"), QStringLiteral("/F")});
        taskkill.start();
        taskkill.waitForFinished(3000);
    }
#endif
}

void EasyTierBackend::onProcessFinished(int exitCode, QProcess::ExitStatus status) {
    if (m_stopping) return;
    m_pollTimer.stop();
    const QString reason =
        status == QProcess::CrashExit
            ? QCoreApplication::translate("Network", "联机引擎异常退出（退出码 %1）").arg(exitCode)
            : QCoreApplication::translate("Network", "联机引擎退出（退出码 %1）").arg(exitCode);
    NetworkObservation observation;
    observation.failure = true;
    observation.failureReason = reason;
    applyObservation(observation);
    emit failed(reason);
    removeConfigFile();
    emitLog(reason);
}

void EasyTierBackend::onProcessError(QProcess::ProcessError error) {
    if (m_stopping) return;
    QString reason;
    switch (error) {
    case QProcess::FailedToStart:
        reason = QCoreApplication::translate("Network", "联机引擎程序无法启动：%1").arg(m_process.errorString());
        break;
    case QProcess::Crashed:
        return;  // finished 里统一处理
    default:
        reason = QCoreApplication::translate("Network", "联机引擎出错：%1").arg(m_process.errorString());
        break;
    }
    NetworkObservation observation;
    observation.failure = true;
    observation.failureReason = reason;
    applyObservation(observation);
    emit failed(reason);
}

void EasyTierBackend::emitLog(const QString &line) {
    if (line.isEmpty()) return;
    QString masked = NetworkSecurityPolicy::maskLine(line, m_secrets);
    if (NetworkSecurityPolicy::containsSecret(masked, m_secrets)) return;
    emit logLine(masked);
}

QList<PeerInfo> EasyTierBackend::parsePeerTable(const QString &text) {
    QList<PeerInfo> peers;
    static const QRegularExpression ipPattern(QStringLiteral("\\b(?:\\d{1,3}\\.){3}\\d{1,3}\\b"));
    static const QRegularExpression latencyPattern(QStringLiteral("(\\d+)\\s*ms"));
    static const QRegularExpression uuidPattern(
        QStringLiteral("\\b[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\\b"));

    for (const QString &rawLine : text.split(QLatin1Char('\n'))) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty()) continue;
        const auto ipMatch = ipPattern.match(line);
        if (!ipMatch.hasMatch()) continue;  // 表头与分隔线都没有 IP，跳过

        PeerInfo peer;
        peer.virtualIp = ipMatch.captured(0);
        const auto uuidMatch = uuidPattern.match(line);
        if (uuidMatch.hasMatch()) peer.peerId = uuidMatch.captured(0);

        const QString lower = line.toLower();
        peer.relayed = lower.contains(QStringLiteral("relay"));
        if (lower.contains(QStringLiteral("p2p")) || lower.contains(QStringLiteral("direct"))) {
            peer.state = PeerState::P2p;
        } else if (peer.relayed) {
            peer.state = PeerState::Relay;
        } else {
            peer.state = PeerState::Online;
        }
        const auto latencyMatch = latencyPattern.match(line);
        if (latencyMatch.hasMatch()) peer.latencyMs = latencyMatch.captured(1).toLongLong();
        peers.append(peer);
    }
    return peers;
}

bool EasyTierBackend::applyRpcStatus(const QJsonObject &root, NetworkSnapshot *snapshot, QString *problem) {
    if (snapshot == nullptr) return false;
    // 不同版本可能把结果包在 data/status 里，先剥一层。
    QJsonObject status = root;
    for (const QString &wrapper : {QStringLiteral("data"), QStringLiteral("status")}) {
        const QJsonValue inner = status.value(wrapper);
        if (inner.isObject()) {
            status = inner.toObject();
            break;
        }
    }

    bool recognized = false;
    const QString ipv4 = readString(status, {QStringLiteral("virtual_ipv4"), QStringLiteral("ipv4"),
                                             QStringLiteral("virtualIp"), QStringLiteral("ip")});
    if (!ipv4.isEmpty()) {
        snapshot->localVirtualIp = ipv4Only(ipv4);
        recognized = true;
    }
    if (status.contains(QStringLiteral("running"))) recognized = true;

    const QJsonValue peersValue = status.contains(QStringLiteral("peers"))
                                      ? status.value(QStringLiteral("peers"))
                                      : status.value(QStringLiteral("peer_list"));
    if (peersValue.isArray()) {
        recognized = true;
        QList<PeerInfo> peers;
        int online = 0;
        int p2p = 0;
        bool relay = false;
        for (const QJsonValue &value : peersValue.toArray()) {
            const QJsonObject item = value.toObject();
            PeerInfo peer;
            peer.peerId = readString(item, {QStringLiteral("peer_id"), QStringLiteral("id"),
                                            QStringLiteral("peerId")});
            peer.hostname = readString(item, {QStringLiteral("hostname"), QStringLiteral("name")});
            peer.virtualIp = ipv4Only(readString(item, {QStringLiteral("ipv4"), QStringLiteral("ip"),
                                                        QStringLiteral("virtual_ipv4")}));
            const QString path = readString(item, {QStringLiteral("route"), QStringLiteral("path"),
                                                   QStringLiteral("state")}).toLower();
            const bool isRelay = readBool(item, {QStringLiteral("relay"), QStringLiteral("is_relay")}) ||
                                 path.contains(QStringLiteral("relay"));
            const bool isP2p = path.contains(QStringLiteral("p2p")) || path.contains(QStringLiteral("direct"));
            peer.relayed = isRelay;
            peer.state = isP2p ? PeerState::P2p : (isRelay ? PeerState::Relay : PeerState::Online);
            const QJsonValue latency = item.value(QStringLiteral("latency_ms"));
            if (latency.isDouble()) peer.latencyMs = latency.toInt();
            peers.append(peer);
            ++online;
            if (peer.state == PeerState::P2p) ++p2p;
            if (isRelay || peer.state == PeerState::Relay) relay = true;
        }
        snapshot->peers = peers;
        snapshot->onlinePeers = online;
        snapshot->p2pPeers = p2p;
        snapshot->relayActive = relay;
    }

    if (!recognized) {
        if (problem) *problem = QCoreApplication::translate("Network", "RPC 返回里没有可识别字段");
        return false;
    }
    return true;
}

}  // namespace Network
