/**
 * @file LauncherInstance.cpp
 * @brief 本地通道的实现（见 LauncherInstance.hpp 的文件头）。
 */

#include "util/LauncherInstance.hpp"

#include "util/DirectorySessionLock.hpp"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDebug>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QHash>
#include <QPointer>
#include <QThread>
#include <QTimer>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace LauncherInstance {
namespace {

/// 一帧最多多少字节。线上只有一个「把窗口摆出来」，带一条路径，8 KiB 足够宽。
constexpr int kFrameMaxBytes = 8 * 1024;
/// 同时排队的连接数上限。第二个进程只会连一条；多出来的一律直接掐掉。
constexpr int kMaxPendingConnections = 4;

constexpr auto kShowAction = "show";
constexpr auto kShownReply = "shown";

/// 本进程已经起过通道的端点名。**同一把锁只起一条**：`listen()` 会在启动时调一次、
/// 切换游戏文件夹时再调一次（那把锁是新握上的，见 `ConnectionsController` 里那段），
/// 同一个名字起第二次只会撞上自己。服务端只在主线程上起，这张表不锁。
QHash<QString, QPointer<QLocalServer>> &listeningEndpoints() {
    static QHash<QString, QPointer<QLocalServer>> endpoints;
    return endpoints;
}

/// @p pid 这个进程现在还在吗；@p recordedName 是锁文件里记着的进程名（不含路径与扩展名）。
///
/// 打不开那个进程（权限不够）或读不到它的名字时按"还在"算：宁可多拒开一次，也不让人去删一个
/// 可能还活着的进程的锁。进程号被别的程序复用了（名字对不上）算"不在" —— 那是陈旧锁。
bool processAlive(qint64 pid, const QString &recordedName) {
    if (pid <= 0) return false;
#ifdef Q_OS_WIN
    HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (handle == nullptr) return true;
    DWORD code = 0;
    if (GetExitCodeProcess(handle, &code) != 0 && code != STILL_ACTIVE) {
        CloseHandle(handle);
        return false;
    }
    if (recordedName.isEmpty()) {
        CloseHandle(handle);
        return true;
    }
    wchar_t buffer[MAX_PATH] = {};
    DWORD size = MAX_PATH;
    QString name;
    if (QueryFullProcessImageNameW(handle, 0, buffer, &size) != 0 && size > 0) {
        name = QString::fromWCharArray(buffer, int(size));
        const int slash = name.lastIndexOf(u'\\');
        if (slash >= 0) name.remove(0, slash + 1);
        const int dot = name.lastIndexOf(u'.');
        if (dot >= 0) name.truncate(dot);
    }
    CloseHandle(handle);
    if (name.isEmpty()) return true;
    return name.compare(recordedName, Qt::CaseInsensitive) == 0;
#else
    // 产品只有 Windows x64；别的平台不判，一律按"还在"，让调用方走拒开那条路。
    Q_UNUSED(recordedName);
    return true;
#endif
}

QByteArray showFrame(const QString &file) {
    QJsonObject frame{{QStringLiteral("action"), QString::fromLatin1(kShowAction)}};
    if (!file.isEmpty()) frame.insert(QStringLiteral("file"), file);
    return QJsonDocument(frame).toJson(QJsonDocument::Compact) + '\n';
}

QByteArray shownFrame() {
    return QJsonDocument(QJsonObject{{QStringLiteral("type"), QString::fromLatin1(kShownReply)}})
               .toJson(QJsonDocument::Compact) +
           '\n';
}

} // namespace

QString endpointFor(const QString &root) {
    const QString name = QStringLiteral("wtfml-launcher-v1-") + DirectorySessionLock::keyFor(root);
    return DirectorySessionLock::socketEndpoint(name);
}

Owner lockOwner(const QString &root) {
    Owner owner;
    if (root.trimmed().isEmpty()) return owner;
    // 只读：QLockFile 不 tryLock() 就只是一个路径，getLockInfo() 读的是盘上那一份。
    const QLockFile probe(DirectorySessionLock::lockFilePath(DirectorySessionLock::keyFor(root)));
    qint64 pid = 0;
    QString host;
    QString app;
    if (!probe.getLockInfo(&pid, &host, &app) || pid <= 0) return owner;
    owner.pid = pid;
    owner.known = true;
    owner.alive = processAlive(pid, app);
    return owner;
}

bool listen(const QStringList &roots, std::function<void(const QString &file)> onShow) {
    QCoreApplication *app = QCoreApplication::instance();
    if (app == nullptr || !onShow) return false;
    bool any = false;
    for (const QString &root : roots) {
        if (root.trimmed().isEmpty()) continue;
        const QString name = endpointFor(root);
        if (listeningEndpoints().value(name)) {
            any = true;  // 这一条已经在听了（重复调用），算成功
            continue;
        }
        auto *server = new QLocalServer(app);
        server->setSocketOptions(QLocalServer::UserAccessOption);
        server->setMaxPendingConnections(kMaxPendingConnections);
        const auto acceptClients = [server, onShow] {
            while (QLocalSocket *socket = server->nextPendingConnection()) {
                socket->setReadBufferSize(kFrameMaxBytes);
                QObject::connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
                // 由读到回执的客户端先关连接。Windows 命名管道若由服务端抢先断开，未读的回执可能丢失。
                // 只发半帧或一直不读回执的客户端也不能长期占用连接。
                QTimer::singleShot(5000, socket, &QLocalSocket::abort);
                // 线上只认一个动作；认不出的帧、没换行的帧、超长的帧一律掐掉这条连接。
                const auto consume = [server, socket, onShow] {
                    if (!server->isListening()) {
                        socket->abort();
                        return;
                    }
                    if (!socket->canReadLine()) {
                        if (socket->bytesAvailable() >= kFrameMaxBytes) socket->abort();
                        return;
                    }
                    // 每条连接只受理一次，等待客户端断开时忽略后续帧。
                    QObject::disconnect(socket, &QLocalSocket::readyRead, socket, nullptr);
                    const QByteArray line = socket->readLine(kFrameMaxBytes + 1);
                    const QJsonDocument doc = QJsonDocument::fromJson(line);
                    if (!doc.isObject() || !line.endsWith('\n')) {
                        socket->abort();
                        return;
                    }
                    const QJsonObject frame = doc.object();
                    if (frame.value(QStringLiteral("action")).toString() != QLatin1String(kShowAction)) {
                        // 认不出的动作：不答话、立刻掐掉，对方那一头照旧走拒开提示。
                        socket->abort();
                        return;
                    }
                    const QString file = frame.value(QStringLiteral("file")).toString();
                    // 等到可以唤回的这一轮才应答。若此间开始退出，交给新进程重新取锁。
                    QTimer::singleShot(0, socket, [server, socket, onShow, file] {
                        if (!server->isListening() || socket->state() != QLocalSocket::ConnectedState) {
                            socket->abort();
                            return;
                        }
                        socket->write(shownFrame());
                        socket->flush();
                        onShow(file);
                    });
                };
                QObject::connect(socket, &QLocalSocket::readyRead, socket, consume);
                // 帧可能已经在我们接上之前就到了：接完立刻收一次。
                if (socket->bytesAvailable() > 0) consume();
            }
        };
        QObject::connect(server, &QLocalServer::newConnection, server, acceptClients);
        if (!server->listen(name)) {
            qWarning() << "[WTFML] instance channel not listening:" << name << server->errorString();
            delete server;
            continue;
        }
        listeningEndpoints().insert(name, server);
        any = true;
        if (server->hasPendingConnections()) acceptClients();
    }
    return any;
}

void stopListening() {
    const auto endpoints = listeningEndpoints();
    listeningEndpoints().clear();
    for (const auto &server : endpoints) {
        if (!server) continue;
        server->close();
        server->deleteLater();
    }
}

bool requestShow(const QString &root, const QString &file, qint64 ownerPid, int timeoutMs, int attempts) {
    if (root.trimmed().isEmpty()) return false;
#ifdef Q_OS_WIN
    // 用户启动的新进程可以把前台权限交给原本持锁的进程。
    if (ownerPid > 0) AllowSetForegroundWindow(static_cast<DWORD>(ownerPid));
#else
    Q_UNUSED(ownerPid);
#endif
    const QString name = endpointFor(root);
    const QByteArray frame = showFrame(file);
    if (frame.size() > kFrameMaxBytes) return false;
    const int rounds = attempts > 0 ? attempts : 1;
    for (int attempt = 0; attempt < rounds; ++attempt) {
        const QDeadlineTimer deadline(timeoutMs);
        QLocalSocket socket;
        socket.setReadBufferSize(kFrameMaxBytes);
        socket.connectToServer(name);
        if (!socket.waitForConnected(timeoutMs)) {
            if (attempt + 1 < rounds) QThread::msleep(100);
            continue;
        }
        if (socket.write(frame) != frame.size() ||
            (socket.bytesToWrite() > 0 && !socket.waitForBytesWritten(int(deadline.remainingTime())) &&
             socket.bytesToWrite() > 0)) {
            socket.abort();
            continue;
        }
        // 对方答一句才算数：连得上却不答话（主线程卡死）不能当成"转交成功"。
        // 等待写完成时回执可能已经到达。先读缓冲，分段应答也共用同一份超时预算。
        while (!socket.canReadLine() && socket.bytesAvailable() < kFrameMaxBytes &&
               socket.state() == QLocalSocket::ConnectedState && !deadline.hasExpired()) {
            if (!socket.waitForReadyRead(int(deadline.remainingTime()))) break;
        }
        if (!socket.canReadLine()) continue;
        const QByteArray reply = socket.readLine(kFrameMaxBytes + 1);
        socket.abort();
        if (!reply.endsWith('\n')) continue;
        const QJsonDocument doc = QJsonDocument::fromJson(reply);
        if (doc.isObject() && doc.object().value(QStringLiteral("type")).toString() == QLatin1String(kShownReply))
            return true;
    }
    return false;
}

} // namespace LauncherInstance
