/**
 * @file ServerWorkspaceController.cpp
 * @brief 实现服务端进程集合与信号汇聚。
 */
#include "controllers/ServerWorkspaceController.hpp"
#include <QCoreApplication>

#include <algorithm>
#include <utility>

#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QTimer>
#include <QtConcurrentRun>

#include "server/ServerRegistry.hpp"
#include "util/AppPaths.hpp"

ServerWorkspaceController::ServerWorkspaceController(QObject *parent)
    : QObject(parent), m_externalTimer(new QTimer(this)) {
    m_externalTimer->setSingleShot(true);
    connect(m_externalTimer, &QTimer::timeout, this, &ServerWorkspaceController::scanExternalServers);
}

bool ServerWorkspaceController::isExternalRunning(const QString &id) const {
    const auto *server = process(id);
    return m_externalIds.contains(id) && !(server && (server->isRunning() || server->isManaged()));
}

QStringList ServerWorkspaceController::externalServerIds() const {
    QStringList ids;
    for (const auto &id : m_externalIds) {
        if (isExternalRunning(id)) ids.append(id);
    }
    return ids;
}

void ServerWorkspaceController::scanExternalServers() {
    if (m_scanningExternal || m_serversRoot.isEmpty()) return;
    m_scanningExternal = true;
    const QString root = m_serversRoot;
    auto *watcher = new QFutureWatcher<QStringList>(this);
    connect(watcher, &QFutureWatcher<QStringList>::finished, this, [this, watcher, root] {
        watcher->deleteLater();
        m_scanningExternal = false;
        if (root != m_serversRoot) {
            m_externalTimer->start(0);
            return;
        }
        // 在上一次扫描结束后再计时，慢盘上也只有一趟。切换目录或刚启动成功的结果不混用。
        m_externalTimer->start(4000);
        auto found = watcher->result();
        found.removeIf([this](const QString &id) {
            const auto *server = process(id);
            return server && (server->isRunning() || server->isManaged());
        });
        const auto previous = std::exchange(m_externalIds, found);
        for (const auto &id : previous) if (!found.contains(id)) emit externalStateChanged(id);
        for (const auto &id : found) if (!previous.contains(id)) emit externalStateChanged(id);
    });
    // 工作者只读取这一趟固定的路径，不触碰当前窗口或全局游戏目录。
    watcher->setFuture(QtConcurrent::run([root, managed = runningServerIds()] {
        QStringList found;
        const QDir servers(root);
        const auto dirs = servers.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name);
        for (const auto &dir : dirs) {
            if (!dir.isJunction() && !managed.contains(dir.fileName()) &&
                ServerRegistry::worldLockedInDirectory(dir.absoluteFilePath())) found.append(dir.fileName());
        }
        return found;
    }));
}

ServerRun::ServerProcess *ServerWorkspaceController::ensureProcess(const QString &serverId) {
    if (serverId.isEmpty()) {
        return nullptr;
    }
    if (ServerRun::ServerProcess *existing = process(serverId)) {
        return existing;
    }
    if (m_serversRoot.isEmpty()) m_serversRoot = QDir(ServerRegistry::rootDir()).absolutePath();
    auto *created = new ServerRun::ServerProcess(this);
    m_processes.insert(serverId, created);
    connect(created, &ServerRun::ServerProcess::message, this,
            &ServerWorkspaceController::message);
    connect(created, &ServerRun::ServerProcess::statusChanged, this,
            &ServerWorkspaceController::statusChanged);
    connect(created, &ServerRun::ServerProcess::connectionChanged, this,
            &ServerWorkspaceController::connectionChanged);
    connect(created, &ServerRun::ServerProcess::lineAppended, this,
            &ServerWorkspaceController::lineAppended);
    connect(created, &ServerRun::ServerProcess::logReset, this,
            &ServerWorkspaceController::logReset);
    connect(created, &ServerRun::ServerProcess::forceKillAvailable, this,
            &ServerWorkspaceController::forceKillAvailable);
    connect(created, &ServerRun::ServerProcess::exited, this,
            &ServerWorkspaceController::exited);
    return created;
}

ServerRun::ServerProcess *ServerWorkspaceController::process(const QString &serverId) const {
    return m_processes.value(serverId, nullptr);
}

QStringList ServerWorkspaceController::runningServerIds() const {
    QStringList ids;
    for (auto it = m_processes.constBegin(); it != m_processes.constEnd(); ++it) {
        if (it.value() != nullptr && it.value()->isRunning()) {
            ids.append(it.key());
        }
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

void ServerWorkspaceController::removeProcess(const QString &serverId) {
    if (ServerRun::ServerProcess *dead = m_processes.take(serverId)) {
        dead->deleteLater();
    }
}

bool ServerWorkspaceController::detach(const QString &serverId) {
    ServerRun::ServerProcess *running = process(serverId);
    if (running == nullptr) {
        return false;
    }
    running->detach();
    return true;
}

void ServerWorkspaceController::restoreManaged(const QStringList &serverIds) {
    const QDir root(ServerRegistry::rootDir());
    if (!m_serversRoot.isEmpty() && QDir(m_serversRoot) != root) {
        m_externalIds.clear();
        m_externalTimer->stop();
        // 服务端名称仅在当前游戏目录内唯一。切换目录只断开前台连接，后台会话继续运行。
        const auto previous = std::exchange(m_processes, {});
        for (auto *old : previous) {
            old->disconnect(this);
            if (old->isRunning() || old->isManaged()) old->detach();
            old->deleteLater();
        }
        emit connectionChanged({});
    }
    m_serversRoot = root.absolutePath();
    if (!m_scanningExternal && !m_externalTimer->isActive()) m_externalTimer->start(0);
    for (const QString &id : serverIds) {
        const auto *current = process(id);
        if (current && (current->isManaged() || current->isRunning())) continue;
        const QString path = root.absoluteFilePath(id);
        const QFileInfo info(path);
        if (!info.isDir() || info.isSymLink() || info.isJunction()) continue;
        // 常规服务端只探测目录锁。没有对应锁时无需分析每一份启动脚本、JAR 和依赖库。
        if (ServerRun::ServerProcess::managedSessionExists(path) && ensureProcess(id)->attachManaged(id, path)) continue;
        const QDir folder(path);
        const QFileInfo jar(folder.filePath(QStringLiteral("server.jar")));
        if (jar.isFile() && !jar.isSymLink() && !jar.isJunction()) continue;
        // 支持外面多套一层的服务端。仅当直接子目录存在会话时，才按标准规则核对入口。
        const auto children = folder.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Unsorted);
        for (const auto &child : children) {
            if (child.isJunction() || !ServerRun::ServerProcess::managedSessionExists(child.absoluteFilePath())) continue;
            if (QDir(ServerRegistry::workingDirectory(id)) == QDir(child.absoluteFilePath())) {
                ensureProcess(id)->attachManaged(id, child.absoluteFilePath());
                break;
            }
        }
    }
}

ServerInstall::Plan ServerWorkspaceController::launchPlan(const QString &serverId,
                                                          QString *problem) {
    if (problem != nullptr) {
        problem->clear();
    }
    const auto entry = ServerRegistry::describe(serverId);
    // 认得出来的启动脚本优先：它写着用户平时怎么起这台服务端（入口、程序参数、JVM 参数）。
    if (entry.startScriptArgs.ok || !entry.installed || !entry.launchJar.isEmpty()) {
        const auto plan = ServerRegistry::jarLaunchPlan(entry);
        if (!plan.ok && problem != nullptr) *problem = plan.problem;
        return plan;
    }
    if (!entry.forgeArgsPath.isEmpty()) {
        const auto plan = ServerRegistry::forgeArgsLaunchPlan(entry);
        if (!plan.ok && problem != nullptr) *problem = plan.problem;
        return plan;
    }
    const ServerModel::Info info = ServerRegistry::readMeta(serverId);
    if (info.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("ServerWorkspaceController", "服务端安装记录缺失，无法确定启动参数。请检查启动文件，或通过启动器重新创建服务端。");
        }
        return {};
    }
    ServerInstall::Request request;
    request.flavor = info.flavor;
    request.gameVersion = info.gameVersion;
    request.loaderVersion = info.loaderVersion;
    request.installerVersion = info.installerVersion;
    request.buildId = info.buildId;
    const ServerInstall::Plan plan = ServerInstall::planFor(request);
    if (!plan.ok && problem != nullptr) {
        *problem = plan.problem;
    }
    return plan;
}

int ServerWorkspaceController::countEnabledMods(const QString &serverDir) {
    const QDir modsDir(QDir(serverDir).filePath(QStringLiteral("mods")));
    int count = 0;
    for (const QFileInfo &info : modsDir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot)) {
        if (info.fileName().endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive)) {
            ++count;
        }
    }
    return count;
}

qint64 ServerWorkspaceController::defaultWorldBytes(const QString &serverDir) {
    qint64 bytes = 0;
    QList<QFileInfo> pending{QFileInfo(QDir(serverDir).filePath(QStringLiteral("world")))};
    while (!pending.isEmpty()) {
        const QFileInfo current = pending.takeLast();
        if (current.isSymLink() || current.isJunction()) {
            continue;
        }
        if (current.isFile()) {
            bytes += current.size();
            continue;
        }
        if (current.isDir()) {
            pending.append(QDir(current.absoluteFilePath())
                               .entryInfoList(QDir::Files | QDir::Dirs | QDir::Hidden | QDir::System
                                              | QDir::NoDotAndDotDot));
        }
    }
    return bytes;
}
