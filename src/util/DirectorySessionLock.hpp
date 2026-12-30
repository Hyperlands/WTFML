#pragma once

#include "AppPaths.hpp"
#include "manage/InstanceFiles.hpp"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QLockFile>
#include <QMutex>
#include <QMutexLocker>
#include <QThread>
#include <memory>

#ifdef Q_OS_LINUX
#include <sys/un.h>
#endif

/// 只在产品 main 中启用。持有到进程退出，避免切目录后仍在收尾的任务失去保护。
namespace DirectorySessionLock {
inline bool enabled = false;
inline QHash<QString, std::shared_ptr<QLockFile>> held;
inline QMutex mutex;

/// 「不够久就当作还在跑」的窗口。
///
/// 为什么**不能**是 0：`QLockFilePrivate::isApparentlyStale()` 只在 `staleLockTime > 0`
/// **且**文件比它旧时才判陈旧。给 0 的效果是"永不过期" —— 启动器被任务管理器结束 /
/// 崩溃 / 断电一次之后，这个数据目录会一直报「已被另一份启动器占用」，而真正的文件是
/// `%TEMP%` 里一串 SHA-256 名字，用户根本找不到（实测：一台开发机上积了 6 个死 PID 的锁）。
///
/// 为什么给 60 秒而不是更久：Qt 判陈旧的**第一道**是"那个 PID 还活着、且进程名对得上"
/// —— 活着的启动器永远不会被抢走，时间这一道只在"读不到对方的进程名"（跨用户/权限不足）
/// 或"PID 已经没了"时才生效。所以 60 秒只在崩溃之后让用户等一分钟，而不会误伤正在跑的
/// 那一份；反过来给十分钟，崩一次就要人干等十分钟，比锁死好不了多少。
inline constexpr int kStaleLockMs = 60 * 1000;

/// 锁文件落在系统临时目录（跨数据目录唯一）。名字是数据根路径的 SHA-256：
/// 路径里的中文/大小写差异都在 keyFor() 里归过了。
///
/// **临时目录不可写时要退到自己的本地数据目录**：有些机器上 `TEMP` 没设、指到
/// 一个不存在或只读的目录（服务账户、精简系统、被策略改过的用户环境），QLockFile
/// 会在"建锁文件"这一步就报权限错，界面只看到"无法取得数据目录的安全锁"，
/// 而数据目录本身完全正常。这里先挑一个**真的能写**的目录；回落之后仍失败，
/// 就把锁路径写进错误里，别再让人猜。
inline QString lockDirectory() {
    const QString temp = QDir::tempPath();
    const QFileInfo tempInfo(temp);
    if (tempInfo.isDir() && tempInfo.isWritable()) {
        return temp;
    }
    // 落到启动器自己的缓存根（`%LOCALAPPDATA%\WTFML\cache`），不再用 AppLocalDataLocation
    // 拼出 `<LOCALAPPDATA>/WTFML/WTFML` 这种第二层。
    const QString fallback = AppPaths::localCacheRoot();
    if (!fallback.isEmpty() && QDir().mkpath(fallback)) {
        const QFileInfo fallbackInfo(fallback);
        if (fallbackInfo.isDir() && fallbackInfo.isWritable()) {
            return fallback;
        }
    }
    return temp;
}

inline QString lockFilePath(const QString &key) {
    return QDir(lockDirectory()).filePath(QStringLiteral("wtfml-directory-%1.lock").arg(key));
}

inline QString keyFor(const QString &root) {
    QString path = QDir::fromNativeSeparators(InstanceFiles::canonicalPath(root));
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    path = path.toCaseFolded();
#endif
    return QString::fromLatin1(QCryptographicHash::hash(path.toUtf8(), QCryptographicHash::Sha256).toHex());
}

/// Qt 将相对端点名拼进临时目录。地址过长时使用短路径，锁文件位置照旧。
inline QString socketEndpoint(const QString &name) {
#ifdef Q_OS_LINUX
    const QString address = QDir(QDir::tempPath()).filePath(name);
    if (QFile::encodeName(address).size() >= static_cast<qsizetype>(sizeof(sockaddr_un::sun_path))) {
        return QDir(QStringLiteral("/tmp")).filePath(name);
    }
#endif
    return name;
}

/// 删掉某个数据目录对应的锁文件。只在用户确认“没有另一份启动器在跑”后调用；
/// 删完再由调用方重新 acquire，不能在这里直接当成已拿到锁。
inline bool removeLockFileFor(const QString &root) {
    if (root.trimmed().isEmpty()) return false;
    const QString path = lockFilePath(keyFor(root));
    if (!QFileInfo::exists(path)) return true;
    return QFile::remove(path);
}

/// 本进程现在是不是握着 @p root 那把锁。**只读地问一句**（不取锁、不碰盘上那一份）。
///
/// 用途只有一个：单实例通道只在握着锁的进程里起（见 `util/LauncherInstance.hpp`）——
/// 没握锁却应答转交，等于替别人的锁做了主。
inline bool holds(const QString &root) {
    if (!enabled || root.trimmed().isEmpty()) return false;
    QMutexLocker guard(&mutex);
    return held.contains(keyFor(root));
}

inline bool acquire(const QString &root, QString *problem = nullptr) {
    if (problem) problem->clear();
    if (!enabled) return true;
    if (root.trimmed().isEmpty()) {
        if (problem) *problem = QCoreApplication::translate("DirectorySessionLock", "未指定数据目录，未继续操作。");
        return false;
    }
    const auto key = keyFor(root);
    const QString lockPath = lockFilePath(key);
    // Background import/backup/upgrade may enter together. Checking then inserting
    // without a mutex both races the QHash and can reject our own second request.
    QMutexLocker guard(&mutex);
    if (held.contains(key)) return true;
    auto lock = std::make_shared<QLockFile>(lockPath);
    lock->setStaleLockTime(kStaleLockMs);
    // 临时目录里的锁文件偶尔会被杀毒/索引短暂占住（共享冲突）；给它两三次机会，
    // 别把一次瞬时占用报成"目录不可用"。
    bool locked = lock->tryLock(0);
    for (int attempt = 0; !locked && attempt < 2; ++attempt) {
        QThread::msleep(50);
        locked = lock->tryLock(0);
    }
    if (!locked) {
        if (problem) {
            *problem = lock->error() == QLockFile::LockFailedError
                ? QCoreApplication::translate("DirectorySessionLock",
                                              "此数据目录已被另一个启动器占用。\n%1\n\n"
                                              "找不到启动器窗口时，请在任务栏右下角的系统托盘（含隐藏图标）"
                                              "找到 WTFML，右键选择「打开完整界面」。\n\n"
                                              "若确认启动器已退出，且上次因崩溃或强制结束留下了锁文件，可删除此文件后重试：\n%2")
                      .arg(QDir::toNativeSeparators(root), QDir::toNativeSeparators(lockPath))
                : QCoreApplication::translate("DirectorySessionLock", "无法取得数据目录的安全锁，未继续操作。\n%1\n\n"
                                 "锁文件：%2")
                      .arg(QDir::toNativeSeparators(root),
                           QDir::toNativeSeparators(lockPath));
        }
        return false;
    }
    held.insert(key, std::move(lock));
    return true;
}

/// 主动放掉本进程拿到的**全部**锁。
///
/// 只有「立即重启」那一条路会调它（见 `MainWindow::onLanguageChanged()`）：新进程起来
/// 第一件事就是取同一把锁，旧进程不先放，它会停在「启动器已在运行」那一屏。`QLockFile`
/// 的析构会解锁文件，所以清掉这一表就够了。
inline void releaseAll() {
    QMutexLocker guard(&mutex);
    held.clear();
}
} // namespace DirectorySessionLock
