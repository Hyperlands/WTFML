#include "server/ServerProcess.hpp"

#include "util/DirectorySessionLock.hpp"
#include "util/WriteDirectoryGuard.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QPointer>
#include <QStandardPaths>
#include <QTimer>

#include <cstring>
#include <limits>
#include <utility>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#elif defined(Q_OS_LINUX)
#include <sys/socket.h>
#endif

namespace ServerRun {
namespace {
constexpr auto kSessionFlag = "--server-session";
constexpr int kConnectTimeoutMs = 5000;
constexpr int kFrameMaxBytes = 256 * 1024;
constexpr int kHistoryMaxChars = 384 * 1024;
constexpr int kMaxLineChars = 32 * 1024;
constexpr int kMaxQueuedBytes = 4 * 1024 * 1024;
constexpr int kMaxCommandChars = 32 * 1024;

QString endpointName(const QString &directory) {
    return QStringLiteral("wtfml-server-v1-") + DirectorySessionLock::keyFor(directory);
}

QString endpoint(const QString &directory) {
    return DirectorySessionLock::socketEndpoint(endpointName(directory));
}

QString leasePath(const QString &directory) {
    return QDir(DirectorySessionLock::lockDirectory()).filePath(endpointName(directory) + QStringLiteral(".lock"));
}

bool activeLease(const QString &directory) {
    const QString path = leasePath(directory);
    if (!QFileInfo::exists(path)) return false;
    QLockFile lease(path);
    lease.setStaleLockTime(0);
    return !lease.tryLock(0) && lease.error() == QLockFile::LockFailedError;
}

/// 锁记录用于核对实际对端，不能单独作为结束进程的依据。
qint64 hostPidFromLease(const QString &directory) {
    qint64 pid = 0;
    QString host, app;
    const QLockFile lease(leasePath(directory));
    return lease.getLockInfo(&pid, &host, &app) && pid > 0 ? pid : 0;
}

bool matchesPeer(const QLocalSocket *socket, qint64 expected) {
    if (expected <= 0 || socket->socketDescriptor() == -1) return false;
#ifdef Q_OS_WIN
    ULONG peer = 0;
    return GetNamedPipeServerProcessId(reinterpret_cast<HANDLE>(socket->socketDescriptor()), &peer) && peer == expected;
#elif defined(Q_OS_LINUX)
    struct ucred peer{};
    socklen_t len = sizeof(peer);
    return getsockopt(int(socket->socketDescriptor()), SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.pid == expected;
#else
    return false;
#endif
}

#ifdef Q_OS_WIN
quint64 creationStamp(HANDLE host) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!host || WaitForSingleObject(host, 0) != WAIT_TIMEOUT ||
        !GetProcessTimes(host, &created, &exited, &kernel, &user)) return 0;
    return (quint64(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

quint64 knownHostStamp(qint64 pid) {
    if (pid <= 0 || pid > (std::numeric_limits<DWORD>::max)() || pid == QCoreApplication::applicationPid()) return 0;
    const HANDLE host = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, DWORD(pid));
    if (!host) return 0;
    const auto stamp = creationStamp(host);
    CloseHandle(host);
    return stamp;
}
#endif

bool sendFrame(QLocalSocket *socket, const QJsonObject &message) {
    if (!socket || socket->state() != QLocalSocket::ConnectedState) return false;
    const QByteArray frame = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
    if (frame.size() > kFrameMaxBytes) return false;
    if (socket->bytesToWrite() + frame.size() > kMaxQueuedBytes) {
        socket->abort();
        return false;
    }
    return socket->write(frame) == frame.size();
}

void readFrames(QLocalSocket *socket, const auto &consume) {
    const QPointer<QLocalSocket> guard(socket);
    while (guard && guard->canReadLine()) {
        const QByteArray line = guard->readLine(kFrameMaxBytes + 1);
        const auto doc = QJsonDocument::fromJson(line);
        if (!doc.isObject() || !line.endsWith('\n')) {
            guard->abort();
            return;
        }
        if (!consume(doc.object())) return;
    }
    if (guard && guard->bytesAvailable() >= kFrameMaxBytes) guard->abort();
}

QJsonObject stateFrame(const ServerProcess &process) {
    return {{QStringLiteral("type"), QStringLiteral("state")},
            {QStringLiteral("status"), static_cast<int>(process.status())},
            {QStringLiteral("startedAt"), process.startedAtMs()},
            {QStringLiteral("gracefulMs"), process.gracefulMs()},
            {QStringLiteral("canKill"), process.forceKillAllowed()},
            {QStringLiteral("nativeConsole"), process.usesNativeConsole()}};
}

int hostSession(QCoreApplication &app, const QStringList &args) {
    if (args.size() < 7) return 2;
    const QString id = args.at(2);
    const QString directory = QFileInfo(args.at(3)).canonicalFilePath();
    const QString program = args.at(4);
    bool validTimeout = false;
    const int gracefulMs = args.at(5).toInt(&validTimeout);
    const bool nativeConsole = args.at(6) == QLatin1String("1");
    if (id.isEmpty() || directory.isEmpty() || !QFileInfo(directory).isDir() ||
        !QFileInfo(program).isAbsolute() || !validTimeout || gracefulMs < 0) return 2;

    QLockFile lease(leasePath(directory));
    lease.setStaleLockTime(0);
    if (!lease.tryLock(0)) return 3;
    QLocalServer listener;
    listener.setSocketOptions(QLocalServer::UserAccessOption);
    listener.setMaxPendingConnections(4);
    ServerProcess process;
    QList<QPointer<QLocalSocket>> clients;
    QJsonObject exitFrame;
    const auto broadcast = [&clients](const QJsonObject &frame) {
        const auto connected = clients;
        for (auto socket : connected) sendFrame(socket, frame);
    };
    const auto finish = [&] {
        if (!lease.isLocked()) return;
        // 收到退出通知后启动器就能再次启动。先关闭旧监听并交还目录锁，避免重连旧会话。
        listener.close();
        lease.unlock();
        broadcast(exitFrame);
        const auto connected = clients;
        for (auto socket : connected) {
            if (socket) socket->disconnectFromServer();
        }
        QTimer::singleShot(500, &app, &QCoreApplication::quit);
    };
    const auto acceptClients = [&] {
        while (QLocalSocket *socket = listener.nextPendingConnection()) {
            if (clients.size() >= listener.maxPendingConnections()) {
                socket->abort();
                socket->deleteLater();
                continue;
            }
            socket->setReadBufferSize(kFrameMaxBytes);
            clients.append(socket);
            QObject::connect(socket, &QLocalSocket::disconnected, socket, [&, socket] {
                clients.removeAll(socket);
                socket->deleteLater();
            });
            const auto receive = [&, socket] {
                readFrames(socket, [&](const QJsonObject &frame) {
                    const QString action = frame.value(QStringLiteral("action")).toString();
                    if (action == QLatin1String("command")) {
                        process.sendCommand(frame.value(QStringLiteral("command")).toString());
                    } else if (action == QLatin1String("stop")) {
                        if (process.status() != ServerModel::Status::Stopping && !process.requestStop()) {
                            sendFrame(socket, {{QStringLiteral("type"), QStringLiteral("stopFailed")}});
                        }
                    } else if (action == QLatin1String("kill")) {
                        process.forceKill();
                    }
                    return true;
                });
            };
            QObject::connect(socket, &QLocalSocket::readyRead, socket, receive);
            const QStringList log = process.logLines();
            qsizetype first = log.size();
            qsizetype chars = 0;
            while (first > 0 && chars < kHistoryMaxChars) {
                chars += qMin<qsizetype>(log.at(--first).size(), kMaxLineChars);
            }
            for (; first < log.size(); ++first) {
                if (!sendFrame(socket, {{QStringLiteral("type"), QStringLiteral("history")},
                                       {QStringLiteral("text"), log.at(first).left(kMaxLineChars)}})) break;
            }
            sendFrame(socket, {{QStringLiteral("type"), QStringLiteral("synced")}});
            sendFrame(socket, stateFrame(process));
            if (!exitFrame.isEmpty()) {
                finish();
                return;
            }
            if (socket->bytesAvailable() > 0) receive();
        }
    };
    // Windows 上控制台可能在 listen 返回前已经接通。先接信号，等进程启动后再发首帧，
    // 避免第一条管道已连接却一直等到第二个客户端进入才收到状态。
    QObject::connect(&listener, &QLocalServer::newConnection, &listener, acceptClients, Qt::QueuedConnection);
    if (!listener.listen(endpoint(directory))) return 4;
    const auto stateChanged = [&] { broadcast(stateFrame(process)); };
    QObject::connect(&process, &ServerProcess::statusChanged, &app, stateChanged);
    QObject::connect(&process, &ServerProcess::forceKillAvailable, &app, stateChanged);
    QObject::connect(&process, &ServerProcess::lineAppended, &app, [&](const QString &, const QString &line) {
        broadcast({{QStringLiteral("type"), QStringLiteral("line")},
                   {QStringLiteral("text"), line.left(kMaxLineChars)}});
    });
    QObject::connect(&process, &ServerProcess::message, &app, [&](const QString &message) {
        broadcast({{QStringLiteral("type"), QStringLiteral("message")}, {QStringLiteral("text"), message}});
    });
    QObject::connect(&process, &ServerProcess::exited, &app, [&](const QString &, int code) {
        exitFrame = {{QStringLiteral("type"), QStringLiteral("exit")},
                     {QStringLiteral("code"), code},
                     {QStringLiteral("killed"), process.wasForceKilled()},
                     {QStringLiteral("status"), static_cast<int>(process.status())}};
        if (clients.isEmpty()) QTimer::singleShot(3000, &app, finish);
        else finish();
    });
    process.start(id, directory, program, args.mid(7), gracefulMs, nativeConsole);
    if (listener.hasPendingConnections()) acceptClients();
    const int result = app.exec();
    listener.disconnect();
    for (auto socket : std::as_const(clients)) {
        if (socket) socket->disconnect();
    }
    return result;
}
}  // namespace

std::optional<int> runServerSessionCommand(int argc, char *argv[]) {
    if (argc < 2 || std::strcmp(argv[1], kSessionFlag) != 0) return std::nullopt;
    QCoreApplication app(argc, argv);
    return hostSession(app, app.arguments());
}

bool ServerProcess::attachManaged(const QString &id, const QString &directory) {
    // `m_hostSocket != nullptr` 也要挡住：会话刚报"已停止"、退出帧还没到的那一瞬，
    // `isRunning()` 已经是 false 了，但那条通道还连着 —— 这时候再 `connectHost()`
    // 会把旧 socket 直接覆盖掉（泄漏一条连接），也会把两趟会话搅在一起。
    if (isRunning() || m_hostSocket != nullptr || !activeLease(directory)) return false;
    const qint64 pid = hostPidFromLease(directory);
    if (pid <= 0) return false;
    m_serverId = id;
    m_dir = directory;
    m_hostPid = pid;
    connectHost(false);
    return true;
}

bool ServerProcess::managedSessionExists(const QString &directory) {
    return QFileInfo::exists(leasePath(directory));
}

void ServerProcess::startManaged(const QString &id, const QString &directory, const QString &program,
                                 const QStringList &arguments, int gracefulMs, bool nativeConsole) {
    if (isRunning() || m_hostSocket) return;
    if (attachManaged(id, directory)) return;
    m_serverId = id;
    m_dir = directory;
    QString problem;
    if (!WriteDirectoryGuard::acquire(directory, &problem)) {
        emit message(problem);
        finishHosted(ServerModel::Status::Crashed, -1);
        return;
    }
    m_gracefulMs = gracefulMs;
    const QString executable = QFileInfo(program).isAbsolute() ? program : QStandardPaths::findExecutable(program);
    const QStringList args = {QString::fromLatin1(kSessionFlag), id, directory,
                              executable, QString::number(gracefulMs),
                              nativeConsole ? QStringLiteral("1") : QStringLiteral("0")};
    qint64 hostPid = 0;
    if (!QProcess::startDetached(QCoreApplication::applicationFilePath(), args + arguments, directory,
                                 &hostPid)) {
        emit message(tr("无法启动服务端后台进程。"));
        finishHosted(ServerModel::Status::Crashed, -1);
        return;
    }
    m_hostPid = hostPid;
    connectHost(true, nativeConsole);
}

void ServerProcess::createHostSocket() {
    m_hostSocket = new QLocalSocket(this);
    m_hostSocket->setReadBufferSize(kFrameMaxBytes);
    connect(m_hostSocket, &QLocalSocket::readyRead, this, &ServerProcess::readHost);
    connect(m_hostSocket, &QLocalSocket::connected, this, [this] {
        // 同一路径的旧进程退出后，排队的停止/命令绝不能送给新一轮服务端。
        if (!matchesPeer(m_hostSocket, m_hostPid)) {
            m_hostSocket->abort();
            return;
        }
#ifdef Q_OS_WIN
        if (!m_hostCreation) m_hostCreation = knownHostStamp(m_hostPid);
#endif
        m_log.clear();
    });
    connect(m_hostSocket, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) {
        if (!m_hostSocket) return;
        // 只记下来（连不上时由超时那一句带出去）：正常启动时头两次尝试本来就会失败
        // （host 还没开始监听），每失败一次就报一条会把日志刷满。
        m_lastHostError = m_hostSocket->errorString();
    });
    connect(m_hostSocket, &QLocalSocket::disconnected, this, [this] {
        const bool lost = m_hostConfirmed;
        if (lost) {
            // 同一份启动器里断线再接回，也要按重连处理，不能把停止命令排给未确认的会话。
            m_reattached = true;
            m_hostWait.restart();
        }
        m_hostConfirmed = false;
        if (m_hostRetry) m_hostRetry->start();
        if (lost) emit connectionChanged(m_serverId);
    });
    // 旧托管进程可能接通了管道却没有发送任何状态。只替换未完成握手的连接，
    // 保留启动超时计时和待发送命令，已经正常运行的空闲控制台不受影响。
    QTimer::singleShot(1500, m_hostSocket, [this, socket = m_hostSocket] {
        if (m_hostSocket != socket || m_hostConfirmed ||
            socket->state() != QLocalSocket::ConnectedState) return;
        socket->disconnect(this);
        socket->abort();
    });
    m_hostSocket->connectToServer(endpoint(m_dir));
}

void ServerProcess::connectHost(bool starting, bool nativeConsole) {
    m_hostStarting = starting;
    m_reattached = !starting;
    m_hostConfirmed = false;
    m_pendingHostStop = false;
    m_nativeConsole = nativeConsole;
#ifdef Q_OS_WIN
    m_hostCreation = starting ? knownHostStamp(m_hostPid) : 0;
#endif
    m_forceKillAllowed = false;
    m_killed = false;
    m_startedAtMs = 0;
    m_log.clear();
    m_lastHostError.clear();
    m_hostWait.start();
    if (!m_hostRetry) {
        m_hostRetry = new QTimer(this);
        connect(m_hostRetry, &QTimer::timeout, this, [this] {
            if (!m_hostSocket || m_hostConfirmed) return;
            // 初次启动要等待后台进程建立锁。接回时锁已经确认，原持有者退出就立即撤下。
            if ((!m_hostStarting || m_hostWait.elapsed() >= kConnectTimeoutMs) && !sameHostLease()) {
                if (m_hostStarting) {
                    emit message(tr("无法连接服务端后台控制台（%1）。")
                                     .arg(m_lastHostError.isEmpty() ? tr("会话进程不在") : m_lastHostError));
                    finishHosted(ServerModel::Status::Crashed, -1);
                } else {
                    disconnectHost();
                    m_startedAtMs = 0;
                    // 没有收到退出帧，结束前台等待即可，不能据此启动另一份服务端。
                    emit connectionChanged(m_serverId);
                    setStatus(ServerModel::Status::Stopped);
                }
                return;
            }
            // 5 秒还连不上（lease 在，说明 host 活着）：把原因说实话，并且放开「强制结束」——
            // 强杀那一路按记下的 host PID 收整棵进程树。重试照旧继续，连上之后以 host 的状态为准。
            if (m_hostWait.elapsed() >= kConnectTimeoutMs && !m_hostTimeoutReported) {
                m_hostTimeoutReported = true;
                const auto reason = m_lastHostError.isEmpty() ? tr("原因未知") : m_lastHostError;
                if (m_hostCreation != 0) {
                    m_forceKillAllowed = true;
                    emit message(tr("无法连接服务端后台控制台（%1），仍在重试；必要时可强制结束服务端。").arg(reason));
                    emit forceKillAvailable(m_serverId);
                } else {
                    emit message(tr("无法连接服务端后台控制台（%1），正在重试。").arg(reason));
                }
            }
            if (m_hostSocket->state() == QLocalSocket::UnconnectedState) {
                // 每趟重试**换一条新 socket**：旧那条可能卡在 Connecting/坏状态上，在原对象上
                // 再 connectToServer 不一定恢复得过来。原来的写法正是这里没兜住的一环：
                // 一次连不上就永远停在「启动中」，而且一句话都没有。
                m_hostSocket->disconnect(this);
                m_hostSocket->abort();
                m_hostSocket->deleteLater();
                m_hostSocket = nullptr;
                createHostSocket();
            }
        });
    }
    m_hostRetry->start(150);
    m_hostTimeoutReported = false;
    // 发出状态前先建好通道，调用方此时才能读到 isRunning() 和原生控制台标志。
    createHostSocket();
    if (starting) setStatus(ServerModel::Status::Starting);
    else {
        m_status = ServerModel::Status::Starting;
        emit connectionChanged(m_serverId);
    }
}

void ServerProcess::readHost() {
    readFrames(m_hostSocket, [this](const QJsonObject &frame) {
        const QString type = frame.value(QStringLiteral("type")).toString();
        if (type == QLatin1String("history") || type == QLatin1String("line")) {
            const QString line = frame.value(QStringLiteral("text")).toString();
            m_log.append(line);
            if (m_log.size() > maxLogLines()) m_log.removeFirst();
            if (type == QLatin1String("line")) emit lineAppended(m_serverId, line);
        } else if (type == QLatin1String("synced")) {
            emit logReset(m_serverId);
        } else if (type == QLatin1String("state")) {
            const int rawStatus = frame.value(QStringLiteral("status")).toInt(-1);
            if (rawStatus < 0 || rawStatus > static_cast<int>(ServerModel::Status::Crashed)) return true;
            const bool first = !m_hostConfirmed;
            m_hostConfirmed = true;
            m_hostTimeoutReported = false;
            m_hostStarting = false;
            m_hostRetry->stop();
            m_nativeConsole = frame.value(QStringLiteral("nativeConsole")).toBool();
            m_startedAtMs = frame.value(QStringLiteral("startedAt")).toInteger();
            m_gracefulMs = frame.value(QStringLiteral("gracefulMs")).toInt();
            const bool canKill = frame.value(QStringLiteral("canKill")).toBool();
            const bool newlyAllowed = canKill && !m_forceKillAllowed;
            m_forceKillAllowed = canKill;
            const auto previous = m_status;
            setStatus(static_cast<ServerModel::Status>(rawStatus));
            if (first && previous == m_status) emit connectionChanged(m_serverId);
            if (newlyAllowed) emit forceKillAvailable(m_serverId);
            const auto queued = std::exchange(m_pendingHostCommands, {});
            for (const auto &command : queued) writeHost(QStringLiteral("command"), command);
            if (m_pendingHostStop && writeHost(QStringLiteral("stop"))) m_pendingHostStop = false;
        } else if (type == QLatin1String("message")) {
            emit message(frame.value(QStringLiteral("text")).toString());
        } else if (type == QLatin1String("stopFailed")) {
            emit message(tr("无法向服务端发送停止命令。"));
            m_forceKillAllowed = true;
            emit forceKillAvailable(m_serverId);
        } else if (type == QLatin1String("exit")) {
            m_killed = frame.value(QStringLiteral("killed")).toBool();
            const auto status = frame.value(QStringLiteral("status")).toInt() ==
                    static_cast<int>(ServerModel::Status::Stopped)
                ? ServerModel::Status::Stopped : ServerModel::Status::Crashed;
            finishHosted(status, frame.value(QStringLiteral("code")).toInt(-1));
            return false;
        }
        return m_hostSocket != nullptr;
    });
}

void ServerProcess::finishHosted(ServerModel::Status status, int code) {
    disconnectHost();
    m_startedAtMs = 0;
    m_forceKillAllowed = false;
    setStatus(status);
    emit exited(m_serverId, code);
}

void ServerProcess::disconnectHost() {
    if (m_hostRetry) m_hostRetry->stop();
    m_pendingHostCommands.clear();
    m_hostPid = 0;
    m_hostCreation = 0;
    m_hostConfirmed = false;
    m_hostStarting = false;
    m_reattached = false;
    m_forceKillAllowed = false;
    m_pendingHostStop = false;
    m_lastHostError.clear();
    if (!m_hostSocket) return;
    auto *socket = std::exchange(m_hostSocket, nullptr);
    socket->disconnect(this);
    socket->abort();
    socket->deleteLater();
}

bool ServerProcess::sameHostLease() const {
    return m_hostPid > 0 && hostPidFromLease(m_dir) == m_hostPid && activeLease(m_dir);
}

bool ServerProcess::killVerifiedHost() {
#ifdef Q_OS_WIN
    // 持有原进程句柄至系统工具结束，避免校验后进程号被复用。
    if (!m_hostCreation || !sameHostLease()) return false;
    const HANDLE host = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, DWORD(m_hostPid));
    if (!host) return false;
    wchar_t systemDir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(systemDir, MAX_PATH);
    const bool valid = n > 0 && n < MAX_PATH && creationStamp(host) == m_hostCreation;
    const bool killed = valid && QProcess::execute(QString::fromWCharArray(systemDir) + QStringLiteral("/taskkill.exe"),
        {QStringLiteral("/PID"), QString::number(m_hostPid), QStringLiteral("/T"), QStringLiteral("/F")}) == 0;
    CloseHandle(host);
    return killed;
#else
    return false;
#endif
}

bool ServerProcess::writeHost(const QString &action, const QString &command) {
    return sendFrame(m_hostSocket, {{QStringLiteral("action"), action}, {QStringLiteral("command"), command}});
}

bool ServerProcess::sendHostedCommand(const QString &command) {
    if (m_nativeConsole || command.size() > kMaxCommandChars ||
        m_pendingHostStop || m_status == ServerModel::Status::Stopping) return false;
    if (m_hostConfirmed) return writeHost(QStringLiteral("command"), command);
    if (!m_hostStarting || m_pendingHostCommands.size() >= 16) return false;
    m_pendingHostCommands.append(command);
    return true;
}

bool ServerProcess::stopHostedAndWait() {
    if (!requestStop()) return false;
    QEventLoop wait;
    bool finished = false;
    const auto connection = connect(this, &ServerProcess::exited, &wait, [&] {
        finished = true;
        wait.quit();
    });
    QTimer timeout;
    timeout.setSingleShot(true);
    connect(&timeout, &QTimer::timeout, &wait, &QEventLoop::quit);
    timeout.start(qMax(0, m_gracefulMs) + kConnectTimeoutMs);
    wait.exec(QEventLoop::ExcludeUserInputEvents);
    if (!finished && (m_forceKillAllowed || !m_hostConfirmed)) {
        forceKill();
        timeout.start(kConnectTimeoutMs);
        wait.exec(QEventLoop::ExcludeUserInputEvents);
    }
    disconnect(connection);
    return finished && !m_killed && m_status == ServerModel::Status::Stopped;
}
}  // namespace ServerRun
