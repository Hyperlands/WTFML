/**
 * @file AgentInstanceLock.cpp
 * @brief 实例锁定的纯判据（见 .hpp）。
 */

#include "AgentInstanceLock.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>

namespace AgentInstanceLocks {

QString gameRootId(const QString &gameRootPath) {
    const QString path = QDir::cleanPath(QDir(gameRootPath).absolutePath());
#ifdef Q_OS_LINUX
    // 旧锁丢失了路径的大小写，连全小写路径也不能安全地继承它。
    const QString canonical = QStringLiteral("linux-v2:") + path;
#else
    const QString canonical = path.toLower();
#endif
    return QStringLiteral("sha256:") +
           QString::fromLatin1(QCryptographicHash::hash(canonical.toUtf8(),
                                                        QCryptographicHash::Sha256)
                                   .toHex());
}

bool lock(AgentSession *session, const AgentInstanceInfo &info, QString *problem) {
    if (session == nullptr || !info.isValid()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentInstanceLock", "没有可锁定的实例。");
        return false;
    }
    AgentInstanceLock value;
    value.id = info.id;
    value.name = info.name;
    value.gameRootId = info.gameRootId;
    value.server = info.server;
    value.lockedAt = QDateTime::currentDateTimeUtc();
    session->meta.instanceLock = value;
    return true;
}

bool switchTo(AgentSession *session, const AgentInstanceInfo &info, QString *problem) {
    return lock(session, info, problem);  // 写入同一格；调用方负责“显式确认”。
}

bool isUsable(const AgentInstanceLock &lock, const AgentInstanceInfo &current) {
    if (!lock.isValid() || !current.isValid() || !current.exists) return false;
    return lock.id == current.id && lock.gameRootId == current.gameRootId && lock.server == current.server;
}

QString chipText(const AgentInstanceLock &lock, const AgentInstanceInfo &current) {
    if (!lock.isValid()) return current.isValid() ? current.name : QCoreApplication::translate("AgentInstanceLock", "无");
    return isUsable(lock, current) ? lock.name : QCoreApplication::translate("AgentInstanceLock", "%1（不可用）").arg(lock.name);
}

}  // namespace AgentInstanceLocks
