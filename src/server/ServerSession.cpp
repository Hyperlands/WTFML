#include "server/ServerProcess.hpp"

#include "util/DirectorySessionLock.hpp"
#include "util/WriteDirectoryGuard.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QPointer>
#include <QStandardPaths>
#include <QTimer>

#include <cstring>
#include <utility>

namespace ServerRun {
namespace {
constexpr auto kSessionFlag = "--server-session";
constexpr int kConnectTimeoutMs = 5000;
constexpr int kFrameMaxBytes = 256 * 1024;
constexpr int kHistoryMaxChars = 384 * 1024;
constexpr int kMaxLineChars = 32 * 1024;
constexpr int kMaxQueuedBytes = 4 * 1024 * 1024;
constexpr int kMaxCommandChars = 32 * 1024;

QString endpoint(const QString &directory) {
    return QStringLiteral("wtfml-server-v1-") + DirectorySessionLock::keyFor(directory);
}

QString leasePath(const QString &directory) {
    return QDir(DirectorySessionLock::lockDirectory()).filePath(endpoint(directory) + QStringLiteral(".lock"));
}

bool activeLease(const QString &directory) {
    const QString path = leasePath(directory);
    if (!QFileInfo::exists(path)) return false;
    QLockFile lease(path);
    lease.setStaleLockTime(0);
    return !lease.tryLock(0) && lease.error() == QLockFile::LockFailedError;
}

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
    if (!listener.listen(endpoint(directory))) return 4;

    ServerProcess process;
    QList<QPointer<QLocalSocket>> clients;
    QJsonObject exitFrame;
    const auto broadcast = [&clients](const QJsonObject &frame) {
        const auto connected = clients;
        for (auto socket : connected) sendFrame(socket, frame);
    };
    const auto finish = [&] {
        listener.close();
        lease.unlock();
        const auto connected = clients;
        for (auto socket : connected) {
            if (socket) socket->disconnectFromServer();
        }
        QTimer::singleShot(500, &app, &QCoreApplication::quit);
    };
    QObject::connect(&listener, &QLocalServer::newConnection, &app, [&] {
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
                sendFrame(socket, exitFrame);
                finish();
                return;
            }
            if (socket->bytesAvailable() > 0) receive();
        }
    });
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
        broadcast(exitFrame);
        if (clients.isEmpty()) QTimer::singleShot(3000, &app, finish);
        else finish();
    });
    process.start(id, directory, program, args.mid(7), gracefulMs, nativeConsole);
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
    if (isRunning() || !activeLease(directory)) return false;
    m_serverId = id;
    m_dir = directory;
    connectHost(false);
    return true;
}

bool ServerProcess::managedSessionExists(const QString &directory) {
    return QFileInfo::exists(leasePath(directory));
}

void ServerProcess::startManaged(const QString &id, const QString &directory, const QString &program,
                                 const QStringList &arguments, int gracefulMs, bool nativeConsole) {
    if (isRunning()) return;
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
    if (!QProcess::startDetached(QCoreApplication::applicationFilePath(), args + arguments, directory)) {
        emit message(tr("无法启动服务端后台进程。"));
        finishHosted(ServerModel::Status::Crashed, -1);
        return;
    }
    connectHost(true);
    // 在后台 host 的第一帧状态回来前，界面也要按用户选的控制台样式摆放按钮。
    m_nativeConsole = nativeConsole;
}

void ServerProcess::connectHost(bool starting) {
    m_hostStarting = starting;
    m_hostConfirmed = false;
    m_pendingHostStop = false;
    m_nativeConsole = false;
    m_forceKillAllowed = false;
    m_killed = false;
    m_startedAtMs = 0;
    m_log.clear();
    m_hostWait.start();
    m_hostSocket = new QLocalSocket(this);
    m_hostSocket->setReadBufferSize(kFrameMaxBytes);
    connect(m_hostSocket, &QLocalSocket::readyRead, this, &ServerProcess::readHost);
    connect(m_hostSocket, &QLocalSocket::connected, this, [this] { m_log.clear(); });
    connect(m_hostSocket, &QLocalSocket::disconnected, this, [this] {
        m_hostWait.restart();
        m_hostConfirmed = false;
        m_hostRetry->start();
    });
    if (!m_hostRetry) {
        m_hostRetry = new QTimer(this);
        connect(m_hostRetry, &QTimer::timeout, this, [this] {
            if (!m_hostSocket || m_hostConfirmed) return;
            if (m_hostWait.elapsed() >= kConnectTimeoutMs && !activeLease(m_dir)) {
                if (m_hostStarting) {
                    emit message(tr("无法连接服务端后台控制台。"));
                    finishHosted(ServerModel::Status::Crashed, -1);
                } else {
                    disconnectHost();
                    m_startedAtMs = 0;
                    setStatus(ServerModel::Status::Stopped);
                }
                return;
            }
            if (m_hostSocket->state() == QLocalSocket::UnconnectedState) {
                m_hostSocket->connectToServer(endpoint(m_dir));
            }
        });
    }
    m_hostRetry->start(150);
    if (starting) setStatus(ServerModel::Status::Starting);
    else m_status = ServerModel::Status::Starting;
    m_hostSocket->connectToServer(endpoint(m_dir));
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
            m_hostConfirmed = true;
            m_hostStarting = false;
            m_hostRetry->stop();
            m_nativeConsole = frame.value(QStringLiteral("nativeConsole")).toBool();
            m_startedAtMs = frame.value(QStringLiteral("startedAt")).toInteger();
            m_gracefulMs = frame.value(QStringLiteral("gracefulMs")).toInt();
            const bool canKill = frame.value(QStringLiteral("canKill")).toBool();
            const bool newlyAllowed = canKill && !m_forceKillAllowed;
            m_forceKillAllowed = canKill;
            setStatus(static_cast<ServerModel::Status>(rawStatus));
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
    if (!m_hostSocket) return;
    auto *socket = std::exchange(m_hostSocket, nullptr);
    socket->disconnect(this);
    socket->abort();
    socket->deleteLater();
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
    if (!finished && m_hostConfirmed && m_forceKillAllowed) {
        forceKill();
        timeout.start(kConnectTimeoutMs);
        wait.exec(QEventLoop::ExcludeUserInputEvents);
    }
    disconnect(connection);
    return finished && !m_killed && m_status == ServerModel::Status::Stopped;
}
}  // namespace ServerRun
