/**
 * @file EasyTierBackend.cpp
 * @brief EasyTier 进程与 easytier-cli 适配实现。
 */

#include "EasyTierBackend.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUuid>

#ifdef Q_OS_WIN
#include <windows.h>
#include <sddl.h>
#endif

namespace Network {
namespace {

// 进程只能从文件读取明文密钥。创建时就限制权限，写完之前不启动引擎。
bool writePrivateConfig(const QString &path, const QByteArray &bytes, QString *problem) {
#ifdef Q_OS_WIN
    // 受保护的 DACL 拒绝继承目录里的共享权限，只有文件所有者有权访问。
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr)) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间配置写入失败：%1").arg(GetLastError());
        return false;
    }
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
    const auto nativePath = QDir::toNativeSeparators(path).toStdWString();
    HANDLE file = CreateFileW(nativePath.c_str(), GENERIC_WRITE, 0, &attributes, CREATE_NEW,
                              FILE_ATTRIBUTE_TEMPORARY, nullptr);
    LocalFree(descriptor);
    if (file == INVALID_HANDLE_VALUE) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间配置写入失败：%1").arg(GetLastError());
        return false;
    }
    DWORD written = 0;
    const bool ok = WriteFile(file, bytes.constData(), DWORD(bytes.size()), &written, nullptr) &&
                    written == DWORD(bytes.size());
    const DWORD error = GetLastError();
    CloseHandle(file);
    if (!ok) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间配置写入失败：%1").arg(error);
        QFile::remove(path);
    }
    return ok;
#else
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly, QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间配置写入失败：%1").arg(file.errorString());
        return false;
    }
    if (file.write(bytes) != bytes.size() || !file.flush()) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间配置写入失败：%1").arg(file.errorString());
        file.remove();
        return false;
    }
    return true;
#endif
}

QString ipv4Only(QString value) {
    const int slash = value.indexOf(QLatin1Char('/'));
    if (slash >= 0) value = value.left(slash);
    value = value.trimmed();
    QHostAddress address;
    return address.setAddress(value) && address.protocol() == QAbstractSocket::IPv4Protocol ? value : QString();
}

/// easytier-core 与 easytier-cli 都是控制台程序；启动器是窗口程序，不加这个每次调用都会闪黑窗。
void hideConsole(QProcess &process) {
#ifdef Q_OS_WIN
    process.setCreateProcessArgumentsModifier(
        [](QProcess::CreateProcessArguments *args) { args->flags |= 0x08000000; });  // CREATE_NO_WINDOW
#else
    Q_UNUSED(process);
#endif
}

/// 把引擎绑到启动器进程上：启动器崩溃或被结束时，系统关掉这个 Job 的最后一个句柄并结束引擎。
/// 整个启动器共用一个 Job，句柄故意不关。
void tieToLauncher(qint64 pid) {
#ifdef Q_OS_WIN
    static const HANDLE job = [] {
        HANDLE handle = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (handle != nullptr) SetInformationJobObject(handle, JobObjectExtendedLimitInformation, &info, sizeof(info));
        return handle;
    }();
    HANDLE process = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, DWORD(pid));
    if (process == nullptr) return;
    if (job != nullptr) AssignProcessToJobObject(job, process);
    CloseHandle(process);
#else
    Q_UNUSED(pid);
#endif
}

/// 引擎还没测出 NAT 类型时给的是 Unknown 或 -。
QString knownNat(const QString &nat) {
    return nat == QStringLiteral("Unknown") || nat == QStringLiteral("-") ? QString() : nat;
}

const char *const kCliObjectName = "easytier-cli";
const char *const kCliDoneProperty = "wtfml.cliDone";

}  // namespace

EasyTierBackend::EasyTierBackend(QObject *parent) : NetworkBackend(parent) {
    m_snapshot.engine = EngineKind::EasyTier;
    m_monitor.reset(RoomState::Stopped, QCoreApplication::translate("Network", "尚未启动"));

    m_pollTimer.setInterval(m_options.pollIntervalMs);
    connect(&m_pollTimer, &QTimer::timeout, this, &EasyTierBackend::poll);
    hideConsole(m_process);
    connect(&m_process, &QProcess::finished, this, &EasyTierBackend::onProcessFinished);
    connect(&m_process, &QProcess::errorOccurred, this, &EasyTierBackend::onProcessError);
    connect(&m_process, &QProcess::readyReadStandardOutput, this, [this] {
        emitLog(QString::fromLocal8Bit(m_process.readAllStandardOutput()));
    });
    connect(&m_process, &QProcess::readyReadStandardError, this, [this] {
        emitLog(QString::fromLocal8Bit(m_process.readAllStandardError()));
    });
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
        if (problem) *problem = QCoreApplication::translate("Network", "联机组件已在运行");
        return false;
    }
    if (m_paths.coreBinary.isEmpty() || !QFileInfo(m_paths.coreBinary).isFile()) {
        if (problem) *problem = QCoreApplication::translate("Network", "找不到 EasyTier 程序：%1").arg(m_paths.coreBinary);
        return false;
    }
    if (m_paths.cliBinary.isEmpty() || !QFileInfo(m_paths.cliBinary).isFile()) {
        if (problem) *problem = QCoreApplication::translate("Network", "找不到 EasyTier 程序：%1").arg(m_paths.cliBinary);
        return false;
    }
    if (m_workDir.isEmpty() || !QDir().mkpath(m_workDir)) {
        if (problem) *problem = QCoreApplication::translate("Network", "联机组件目录不可用：%1").arg(m_workDir);
        return false;
    }
    const quint16 rpcPort = NetworkSecurityPolicy::pickLoopbackPort(problem);
    if (rpcPort == 0) return false;
    const quint16 listenPort = NetworkSecurityPolicy::pickUdpPort(problem);
    if (listenPort == 0) return false;

    m_room = room;
    m_stopping = false;
    m_probeInFlight = false;
    m_rpcSeen = false;
    m_rpcDeadline.start();
    m_binding = RuntimeBinding{};
    m_binding.rpcHost = QStringLiteral("127.0.0.1");
    m_binding.rpcPort = rpcPort;
    m_binding.workDir = m_workDir;
    m_binding.startedAt = QDateTime::currentDateTimeUtc();
    rememberSecrets(room);

    m_snapshot = NetworkSnapshot{};
    m_snapshot.engine = EngineKind::EasyTier;
    m_snapshot.processRunning = false;
    m_monitor.reset(RoomState::Starting, QCoreApplication::translate("Network", "正在启动联机组件"));

    if (!writeConfigFile(room, listenPort, problem)) {
        publish(RoomState::Failed, problem ? *problem : QCoreApplication::translate("Network", "房间配置写入失败"));
        return false;
    }

    QStringList arguments;
    arguments << QStringLiteral("-c") << m_configPath;
    arguments << NetworkSecurityPolicy::easyTierArguments(room, m_options.policy, rpcPort);
    m_process.setProgram(m_paths.coreBinary);
    m_process.setArguments(arguments);
    m_process.setWorkingDirectory(m_workDir);
    m_process.setProcessChannelMode(QProcess::SeparateChannels);
    m_process.start();
    if (!m_process.waitForStarted(m_options.startTimeoutMs)) {
        const QString reason = QCoreApplication::translate("Network", "联机组件启动超时：%1").arg(m_process.errorString());
        publish(RoomState::Failed, reason);
        if (problem) *problem = reason;
        teardownProcess(m_options.stopTimeoutMs);
        removeConfigFile();
        return false;
    }

    m_binding.pid = m_process.processId();
    tieToLauncher(m_binding.pid);
    m_snapshot.processRunning = true;
    publish(RoomState::Starting, QCoreApplication::translate("Network", "联机组件已启动，等待本机 RPC 就绪"));
    emitLog(QCoreApplication::translate("Network", "已启动 EasyTier（PID %1，RPC 127.0.0.1:%2）").arg(m_binding.pid).arg(rpcPort));
    m_pollTimer.start();
    poll();
    return true;
}

void EasyTierBackend::stop() {
    if (m_stopping) return;
    m_stopping = true;
    m_pollTimer.stop();
    killCliProcesses();
    m_probeInFlight = false;
    if (m_snapshot.state != RoomState::Stopped) publish(RoomState::Stopping, QCoreApplication::translate("Network", "正在停止联机组件"));
    teardownProcess(m_options.stopTimeoutMs);
    removeConfigFile();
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
}

bool EasyTierBackend::writeConfigFile(const RoomConfig &room, quint16 listenPort, QString *problem) {
    // 旧引擎收尾时会删自己的配置，和新引擎同名就会误删。
    const auto name = QStringLiteral("easytier-%1.toml").arg(QUuid::createUuid().toString(QUuid::Id128));
    const auto path = QDir(m_workDir).filePath(name);
    if (!NetworkSecurityPolicy::secretLooksStrong(room.networkSecret)) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间凭据强度不足，拒绝写入配置");
        return false;
    }
    const QString config = NetworkSecurityPolicy::easyTierConfig(room, m_options.policy, listenPort);
    if (!writePrivateConfig(path, config.toUtf8(), problem)) return false;
    m_configPath = path;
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

void EasyTierBackend::runCli(const QStringList &arguments, CliDone done) {
    auto *cli = new QProcess(this);
    cli->setObjectName(QLatin1String(kCliObjectName));
    cli->setProgram(m_paths.cliBinary);
    cli->setArguments(QStringList{QStringLiteral("-p"), QStringLiteral("127.0.0.1:%1").arg(m_binding.rpcPort)} +
                      arguments);
    cli->setWorkingDirectory(m_workDir);
    hideConsole(*cli);
    // finished、errorOccurred 与超时可能先后到，只认第一次；killCliProcesses 也靠这个标记掐掉回调。
    const auto finish = [cli, done](bool ok, const QString &problem) {
        if (cli->property(kCliDoneProperty).toBool()) return;
        cli->setProperty(kCliDoneProperty, true);
        const QByteArray output = cli->readAllStandardOutput();
        cli->deleteLater();
        if (done) done(ok, output, problem);
    };
    connect(cli, &QProcess::finished, this, [cli, finish](int exitCode, QProcess::ExitStatus status) {
        const bool ok = status == QProcess::NormalExit && exitCode == 0;
        finish(ok, ok ? QString() : QString::fromLocal8Bit(cli->readAllStandardError()).trimmed().left(400));
    });
    connect(cli, &QProcess::errorOccurred, this, [cli, finish](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) finish(false, cli->errorString());
    });
    auto *guard = new QTimer(cli);
    guard->setSingleShot(true);
    connect(guard, &QTimer::timeout, this, [cli, finish] {
        finish(false, QCoreApplication::translate("Network", "easytier-cli 查询超时"));
        cli->kill();
    });
    guard->start(m_options.cliTimeoutMs);
    cli->start();
}

void EasyTierBackend::killCliProcesses() {
    for (QProcess *cli : findChildren<QProcess *>(QLatin1String(kCliObjectName), Qt::FindDirectChildrenOnly)) {
        cli->setProperty(kCliDoneProperty, true);
        cli->kill();
        cli->deleteLater();
    }
}

void EasyTierBackend::poll() {
    if (!processRunning() || m_probeInFlight) return;
    m_probeInFlight = true;
    runCli({QStringLiteral("-o"), QStringLiteral("json"), QStringLiteral("peer")},
           [this](bool ok, const QByteArray &output, const QString &problem) { onPeerProbe(ok, output, problem); });
}

void EasyTierBackend::onPeerProbe(bool ok, const QByteArray &output, const QString &problem) {
    m_probeInFlight = false;
    if (m_stopping || !processRunning()) return;
    NetworkSnapshot probe;
    QString parseProblem;
    if (ok && parsePeerJson(output, &probe, &parseProblem)) {
        m_rpcSeen = true;
        m_snapshot.localVirtualIp = probe.localVirtualIp;
        m_snapshot.localNatType = probe.localNatType;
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
    const QString reason = ok ? parseProblem : problem;
    // 查通过之后的偶发失败（子进程超时、引擎正忙）保留上一份快照，不把房间打回 Starting。
    if (m_rpcSeen) {
        emitLog(QCoreApplication::translate("Network", "读取联机节点状态失败：%1").arg(reason));
        return;
    }
    if (m_rpcDeadline.elapsed() > m_options.rpcTimeoutMs) {
        failStartup(reason);
        return;
    }
    NetworkObservation observation;
    observation.processRunning = true;
    applyObservation(observation);
}

void EasyTierBackend::failStartup(const QString &problem) {
    const QString reason = QCoreApplication::translate("Network", "联机组件的本机 RPC 未就绪：%1").arg(problem);
    NetworkObservation observation;
    observation.failure = true;
    observation.failureReason = reason;
    m_pollTimer.stop();
    // 收尾期间屏蔽 QProcess 的延迟回调，避免一次故障发出两次失败通知。
    m_stopping = true;
    killCliProcesses();
    teardownProcess(m_options.stopTimeoutMs);
    m_stopping = false;
    applyObservation(observation);
    emit failed(reason);
    removeConfigFile();
}

void EasyTierBackend::addPortForward(const PortForwardRule &rule,
                                     std::function<void(bool ok, const QString &problem)> done) {
    if (!processRunning() || m_binding.rpcPort == 0) {
        if (done) done(false, QCoreApplication::translate("Network", "联机组件未运行"));
        return;
    }
    const QStringList target{rule.proto == QStringLiteral("udp") ? QStringLiteral("udp") : QStringLiteral("tcp"),
                             rule.bindAddr, rule.dstAddr};
    runCli(QStringList{QStringLiteral("port-forward"), QStringLiteral("add")} + target,
           [this, rule, done](bool ok, const QByteArray &, const QString &problem) {
               if (ok) {
                   if (done) done(true, {});
                   return;
               }
               // 2.6.4 加失败（例如本机端口被占）的规则仍留在引擎配置里，会连累之后加的每一条：撤干净再回报。
               removePortForward(rule, [done, problem] {
                   if (done) done(false, problem);
               });
           });
}

void EasyTierBackend::removePortForward(const PortForwardRule &rule, std::function<void()> done) {
    if (!processRunning() || m_binding.rpcPort == 0) {
        if (done) done();
        return;
    }
    runCli({QStringLiteral("port-forward"), QStringLiteral("remove"),
            rule.proto == QStringLiteral("udp") ? QStringLiteral("udp") : QStringLiteral("tcp"), rule.bindAddr,
            rule.dstAddr},
           [done](bool, const QByteArray &, const QString &) {
               if (done) done();
           });
}

void EasyTierBackend::inboundSources(quint16 port,
                                     std::function<void(bool ok, const QStringList &sources)> done) {
    if (!processRunning() || m_binding.rpcPort == 0) {
        if (done) done(false, {});
        return;
    }
    runCli({QStringLiteral("-o"), QStringLiteral("json"), QStringLiteral("proxy")},
           [port, done](bool ok, const QByteArray &output, const QString &) {
               if (done) done(ok, ok ? parseProxySources(output, port) : QStringList());
           });
}

void EasyTierBackend::teardownProcess(int timeoutMs) {
    if (!processRunning()) return;
    // 引擎是控制台程序，收不到 terminate() 发的窗口消息，等它自行退出必然超时，直接结束。
    m_process.kill();
    if (m_process.waitForFinished(timeoutMs)) return;
#ifdef Q_OS_WIN
    // Qt 的 kill 只打直接子进程；Windows 上再用 taskkill 收子树，参数走数组不经 cmd。
    if (m_binding.pid > 0) {
        QProcess taskkill;
        hideConsole(taskkill);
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
    killCliProcesses();
    const QString reason = status == QProcess::CrashExit ? QCoreApplication::translate("Network", "联机组件异常退出（退出码 %1）").arg(exitCode)
                                                         : QCoreApplication::translate("Network", "联机组件已退出（退出码 %1）").arg(exitCode);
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
        reason = QCoreApplication::translate("Network", "联机组件无法启动：%1").arg(m_process.errorString());
        break;
    case QProcess::Crashed:
        return;  // finished 里统一处理
    default:
        reason = QCoreApplication::translate("Network", "联机组件出错：%1").arg(m_process.errorString());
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

bool EasyTierBackend::parsePeerJson(const QByteArray &json, NetworkSnapshot *snapshot, QString *problem) {
    if (snapshot == nullptr) return false;
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError || !document.isArray()) {
        if (problem) *problem = QCoreApplication::translate("Network", "easytier-cli 返回的节点表不是 JSON 数组");
        return false;
    }
    snapshot->localVirtualIp.clear();
    snapshot->peers.clear();
    snapshot->onlinePeers = 0;
    snapshot->p2pPeers = 0;
    snapshot->relayActive = false;
    for (const QJsonValue &value : document.array()) {
        const QJsonObject row = value.toObject();
        const QString cost = row.value(QStringLiteral("cost")).toString();
        const QString ip = ipv4Only(row.value(QStringLiteral("ipv4")).toString());
        if (cost == QStringLiteral("Local")) {
            snapshot->localVirtualIp = ip;  // 本机：没分到地址时为空
            snapshot->localNatType = knownNat(row.value(QStringLiteral("nat_type")).toString());
            continue;
        }
        PeerInfo peer;
        peer.peerId = row.value(QStringLiteral("id")).toVariant().toString();
        peer.hostname = row.value(QStringLiteral("hostname")).toString();
        peer.virtualIp = ip;
        peer.natType = knownNat(row.value(QStringLiteral("nat_type")).toString());
        bool latencyOk = false;
        const double latency = row.value(QStringLiteral("lat_ms")).toString().toDouble(&latencyOk);
        if (latencyOk) peer.latencyMs = qRound64(latency);
        // cost：`p2p` 是直连，`relay(N)` 是经 N 跳转发；没有虚拟 IP 的是公共
        // 发现节点或还没分到地址的成员，不计入在线数。
        if (ip.isEmpty()) {
            peer.state = PeerState::Connecting;
        } else if (cost == QStringLiteral("p2p")) {
            peer.state = PeerState::P2p;
        } else if (cost.startsWith(QStringLiteral("relay"))) {
            peer.state = PeerState::Relay;
            peer.relayed = true;
        } else {
            peer.state = PeerState::Online;
        }
        snapshot->peers.append(peer);
        if (peer.state == PeerState::Connecting) continue;
        ++snapshot->onlinePeers;
        if (peer.state == PeerState::P2p) ++snapshot->p2pPeers;
        if (peer.relayed) snapshot->relayActive = true;
    }
    snapshot->peerCount = snapshot->peers.size();
    return true;
}

QStringList EasyTierBackend::parseProxySources(const QByteArray &json, quint16 port) {
    QStringList sources;
    for (const QJsonValue &value : QJsonDocument::fromJson(json).array()) {
        const QJsonObject entry = value.toObject();
        if (entry.value(QStringLiteral("state")).toString() == QStringLiteral("Closed")) continue;
        const QString dst = entry.value(QStringLiteral("dst")).toString();
        if (dst.mid(dst.lastIndexOf(QLatin1Char(':')) + 1).toUInt() != port) continue;
        const QString src = entry.value(QStringLiteral("src")).toString();
        if (!ipv4Only(src.section(QLatin1Char(':'), 0, 0)).isEmpty()) sources.append(src);
    }
    return sources;
}

}  // namespace Network
