/**
 * @file LauncherCacheJanitor.cpp
 * @brief 见头文件：扫描、删除与启动时的保守回收。
 */

#include "LauncherCacheJanitor.hpp"

#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentWorkspaceStore.hpp"
#include "manage/FolderManager.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QRegularExpression>
#include <QSet>

namespace LauncherCacheJanitor {
namespace {

/// 升级事务的阶段记录上限（和 `InstanceUpgrade` 读 journal 的那条线一样）。
constexpr qint64 kJournalMaxBytes = 64 * 1024;

QString cacheRoot(const QString &gameDir) {
    return AppPaths::launcherCacheDirFor(gameDir);
}

QString workspacesRoot(const QString &gameDir) {
    return cacheRoot(gameDir) + QStringLiteral("/agent-workspaces");
}

QString upgradesRoot(const QString &gameDir) {
    return cacheRoot(gameDir) + QStringLiteral("/instance-upgrades");
}

QString reportsRoot(const QString &gameDir) {
    return cacheRoot(gameDir) + QStringLiteral("/operation-reports");
}

QStringList stagingRoots(const QString &gameDir) {
    const QString cache = cacheRoot(gameDir);
    return {cache + QStringLiteral("/instance-upgrades/core-staging"),
            cache + QStringLiteral("/loader-work"),
            cache + QStringLiteral("/operation-staging")};
}

QString normalized(const QString &path) {
    return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

bool samePath(const QString &a, const QString &b) {
    return QString::compare(normalized(a), normalized(b), Qt::CaseInsensitive) == 0;
}

/// 工作区登记里"这一份已经用完"的状态。`ready` / `running` / `copying` / `preparing`
/// 一律不算：它们要么还挂在活动事务上，要么没人说得清是不是还在用。
bool endedWorkspaceStatus(const QString &status) {
    return status == QLatin1String("committed") || status == QLatin1String("rolled_back") ||
           status == QLatin1String("cancelled") || status == QLatin1String("failed") ||
           status == QLatin1String("done") || status == QLatin1String("cleaned");
}

/// 一棵树的字节数。链接一律不跟进去数（删的时候也不跟）。
qint64 treeBytes(const QString &path) {
    qint64 total = 0;
    QDirIterator it(path, QDir::Files | QDir::Hidden | QDir::System | QDir::NoSymLinks,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        total += it.fileInfo().size();
    }
    return total;
}

void scanWorkspaces(const QString &gameDir, const Options &options, QList<Item> *items) {
    AgentWorkspaceStore store(options.workspaceRecordsRoot, workspacesRoot(gameDir));
    QList<AgentWorkspaceRecord> records;
    if (!store.list(&records, nullptr)) return;

    // 事务记录读不出来就一律不动：不知道哪一份工作区还挂在活动事务上。
    AgentRepairTransactionStore transactions(options.transactionRoot);
    QList<AgentRepairTransactionRecord> allTransactions;
    QString transactionProblem;
    transactions.list(&allTransactions, &transactionProblem);
    QSet<QString> activeWorkspaces;
    if (transactionProblem.isEmpty()) {
        for (const AgentRepairTransactionRecord &record : allTransactions) {
            if (!record.workspaceId.isEmpty() && record.active()) {
                activeWorkspaces.insert(record.workspaceId);
            }
        }
    }

    const QDateTime cutoff =
        QDateTime::currentDateTimeUtc().addDays(-qMax(0, options.workspaceRetentionDays));
    for (const AgentWorkspaceRecord &record : records) {
        if (!QFileInfo::exists(record.rootPath)) continue;  // 物理目录已经不在
        Item item;
        item.category = Category::AgentWorkspace;
        item.id = record.id;
        item.path = record.rootPath;
        item.lastTouched = record.updatedAt.isValid() ? record.updatedAt : record.createdAt;
        if (!transactionProblem.isEmpty()) {
            item.reason = QStringLiteral("读不到修复事务记录");  // i18n-ignore
        } else if (activeWorkspaces.contains(record.id)) {
            item.reason = QStringLiteral("修复事务还在进行");  // i18n-ignore
        } else if (!endedWorkspaceStatus(record.status)) {
            item.reason = QStringLiteral("工作区没有收尾记录");  // i18n-ignore
        } else {
            item.reclaimable = true;
            item.autoClean = item.lastTouched.isValid() && item.lastTouched <= cutoff;
        }
        if (item.reclaimable && options.measure) item.bytes = treeBytes(item.path);
        items->append(item);
    }
}

void scanUpgradeRollback(const QString &gameDir, const Options &options, QList<Item> *items) {
    const QString root = upgradesRoot(gameDir);
    const QDir dir(root);
    if (!dir.exists()) return;
    static const QRegularExpression idShape(QStringLiteral("^[A-Za-z0-9-]{1,80}$"));
    const QStringList ids =
        dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name);
    for (const QString &id : ids) {
        if (id == QLatin1String("core-staging")) continue;
        if (!idShape.match(id).hasMatch()) continue;
        const QString transactionDir = root + QLatin1Char('/') + id;
        QFile journal(transactionDir + QStringLiteral("/journal.json"));
        if (!journal.open(QIODevice::ReadOnly) || journal.size() > kJournalMaxBytes) continue;
        const QJsonObject json = QJsonDocument::fromJson(journal.readAll()).object();
        journal.close();
        // 认不出是谁的事务就不动；没走到头的事务（prepared / original_retained /
        // rollback_pending / copy_*）留着给启动恢复。
        if (json.value(QStringLiteral("transactionId")).toString() != id) continue;
        const QString state = json.value(QStringLiteral("state")).toString();
        if (state != QLatin1String("committed") && state != QLatin1String("rolled_back")) continue;
        for (const QString &part : {QStringLiteral("original"), QStringLiteral("replaced")}) {
            const QString path = transactionDir + QLatin1Char('/') + part;
            if (!QFileInfo(path).isDir()) continue;
            Item item;
            item.category = Category::UpgradeRollback;
            item.id = id;
            item.path = path;
            item.lastTouched = QFileInfo(path).lastModified();
            // 回滚材料：只有用户明确点名才删，自动档一律不碰。
            item.reclaimable = true;
            item.autoClean = false;
            if (options.measure) item.bytes = treeBytes(path);
            items->append(item);
        }
    }
}

void scanStaging(const QString &gameDir, const Options &options, QList<Item> *items) {
    for (const QString &root : stagingRoots(gameDir)) {
        const QDir dir(root);
        if (!dir.exists()) continue;
        const QStringList names =
            dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name);
        for (const QString &name : names) {
            const QString path = dir.filePath(name);
            Item item;
            item.category = Category::StaleStaging;
            item.id = name;
            item.path = path;
            item.lastTouched = QFileInfo(path).lastModified();
            if (!isSafeWorkDir(root, path)) {
                item.reason = QStringLiteral("不是本模块的 UUID 暂存");  // i18n-ignore
                items->append(item);
                continue;
            }
            QLockFile lock(root + QLatin1Char('/') + name + QStringLiteral(".lock"));
            lock.setStaleLockTime(0);
            if (!lock.tryLock()) {
                item.reason = QStringLiteral("暂存正被占用");  // i18n-ignore
                items->append(item);
                continue;
            }
            const bool stale = workDirIsStale(path, options.staleStagingMs);
            lock.unlock();
            if (!stale) {
                item.reason = QStringLiteral("暂存还在使用期内");  // i18n-ignore
                items->append(item);
                continue;
            }
            item.reclaimable = true;
            item.autoClean = true;
            if (options.measure) item.bytes = treeBytes(path);
            items->append(item);
        }
    }
}

void scanReports(const QString &gameDir, const Options &options, QList<Item> *items) {
    const QString root = reportsRoot(gameDir);
    const QDir dir(root);
    if (!dir.exists()) return;
    // 只认本模块写的那两种名字，按修改时间新的在前。
    QFileInfoList reports;
    const QFileInfoList files = dir.entryInfoList(QDir::Files | QDir::NoSymLinks, QDir::Time);
    for (const QFileInfo &info : files) {
        const QString name = info.fileName();
        if (name.endsWith(QLatin1String(".json")) ||
            name.endsWith(QLatin1String(".json.failure.txt"))) {
            reports.append(info);
        }
    }
    const int keep = qMax(0, options.reportKeepCount);
    for (int i = keep; i < reports.size(); ++i) {
        const QFileInfo &info = reports.at(i);
        Item item;
        item.category = Category::OldReport;
        item.id = info.fileName();
        item.path = info.absoluteFilePath();
        item.lastTouched = info.lastModified();
        item.bytes = options.measure ? info.size() : 0;
        // 报告可能被"上次失败原因"引用，只在用户点名时删。
        item.reclaimable = true;
        item.autoClean = false;
        items->append(item);
    }
}

const Item *findRequested(const QList<Item> &requested, const QString &path) {
    for (const Item &item : requested) {
        if (samePath(item.path, path)) return &item;
    }
    return nullptr;
}

bool removeItem(const QString &gameDir, const Options &options, const Item &item, QString *problem) {
    switch (item.category) {
    case Category::AgentWorkspace: {
        AgentWorkspaceStore store(options.workspaceRecordsRoot, workspacesRoot(gameDir));
        return store.removeWorkspaceTree(item.id, problem);
    }
    case Category::UpgradeRollback: {
        const QString root = upgradesRoot(gameDir);
        const QString transactionDir = QFileInfo(item.path).absolutePath();
        const QString transactionId = QFileInfo(transactionDir).fileName();
        if (transactionId.isEmpty() ||
            !samePath(transactionDir, root + QLatin1Char('/') + transactionId)) {
            if (problem != nullptr) *problem = QStringLiteral("事务目录不在预期位置");  // i18n-ignore
            return false;
        }
        QLockFile lock(root + QLatin1Char('/') + transactionId + QStringLiteral(".lock"));
        lock.setStaleLockTime(0);
        if (!lock.tryLock()) {
            if (problem != nullptr) *problem = QStringLiteral("升级事务正在运行");  // i18n-ignore
            return false;
        }
        const bool removed = removeTreeWithoutFollowingLinks(item.path);
        lock.unlock();
        if (!removed && problem != nullptr) {
            *problem = QStringLiteral("目录删不掉，可能仍被占用");  // i18n-ignore
        }
        return removed;
    }
    case Category::StaleStaging: {
        const QString root = QFileInfo(item.path).absolutePath();
        QLockFile lock(root + QLatin1Char('/') + item.id + QStringLiteral(".lock"));
        lock.setStaleLockTime(0);
        if (!lock.tryLock()) {
            if (problem != nullptr) *problem = QStringLiteral("暂存正被占用");  // i18n-ignore
            return false;
        }
        bool removed = false;
        if (isSafeWorkDir(root, item.path) && workDirIsStale(item.path, options.staleStagingMs)) {
            removed = removeWorkDirSafely(root, item.path);
        }
        lock.unlock();
        if (!removed && problem != nullptr) {
            *problem = QStringLiteral("暂存删不掉，可能仍被占用");  // i18n-ignore
        }
        return removed;
    }
    case Category::OldReport: {
        if (!samePath(QFileInfo(item.path).absolutePath(), reportsRoot(gameDir))) {
            if (problem != nullptr) *problem = QStringLiteral("报告不在预期位置");  // i18n-ignore
            return false;
        }
        const bool removed = QFile::remove(item.path) || !QFileInfo::exists(item.path);
        if (!removed && problem != nullptr) {
            *problem = QStringLiteral("报告删不掉");  // i18n-ignore
        }
        return removed;
    }
    }
    if (problem != nullptr) *problem = QStringLiteral("未知类别");  // i18n-ignore
    return false;
}

}  // namespace

QList<Item> scan(const QString &gameDir, const Options &options) {
    QList<Item> items;
    if (gameDir.isEmpty()) return items;
    scanWorkspaces(gameDir, options, &items);
    scanUpgradeRollback(gameDir, options, &items);
    scanStaging(gameDir, options, &items);
    scanReports(gameDir, options, &items);
    return items;
}

CleanResult clean(const QString &gameDir, const QList<Item> &requested, const Options &options) {
    CleanResult result;
    if (gameDir.isEmpty() || requested.isEmpty()) return result;
    Options rescan = options;
    rescan.measure = false;
    const QList<Item> fresh = scan(gameDir, rescan);
    for (const Item &item : fresh) {
        if (!item.reclaimable) continue;
        const Item *wanted = findRequested(requested, item.path);
        if (wanted == nullptr) continue;  // 清单里没点名的路径一个字节都不动
        QString problem;
        if (removeItem(gameDir, rescan, item, &problem)) {
            result.removed.append(item.path);
            result.freedBytes += wanted->bytes;
        } else {
            result.failed.append(item.path);
        }
    }
    return result;
}

CleanResult autoClean(const QString &gameDir, const Options &options) {
    Options scanOptions = options;
    scanOptions.measure = false;
    QList<Item> wanted;
    for (const Item &item : scan(gameDir, scanOptions)) {
        if (item.autoClean) wanted.append(item);
    }
    return clean(gameDir, wanted, scanOptions);
}

QString categoryLabel(Category category) {
    switch (category) {
    case Category::AgentWorkspace:
        return QCoreApplication::translate("LauncherCacheJanitor", "智能体工作区副本");
    case Category::UpgradeRollback:
        return QCoreApplication::translate("LauncherCacheJanitor", "升级回滚材料");
    case Category::StaleStaging:
        return QCoreApplication::translate("LauncherCacheJanitor", "过期暂存");
    case Category::OldReport:
        return QCoreApplication::translate("LauncherCacheJanitor", "旧操作报告");
    }
    return QString();
}

}  // namespace LauncherCacheJanitor
