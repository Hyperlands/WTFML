/**
 * @file LauncherCacheJanitor.cpp
 * @brief 见头文件：扫描、删除与启动时的保守回收。
 */

#include "LauncherCacheJanitor.hpp"

#include "agent/AgentBackupIndex.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentWorkspaceStore.hpp"
#include "manage/BackupFiles.hpp"
#include "manage/FolderManager.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QRegularExpression>
#include <QSet>
#include <QUuid>

#include <algorithm>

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

QString snapshotsRoot(const QString &gameDir) {
    return cacheRoot(gameDir) + QStringLiteral("/backups/instances");
}

QString filesBackupsRoot(const QString &gameDir) {
    return cacheRoot(gameDir) + QStringLiteral("/backups/files");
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
#ifdef Q_OS_WIN
    return QString::compare(normalized(a), normalized(b), Qt::CaseInsensitive) == 0;
#else
    return normalized(a) == normalized(b);
#endif
}

bool isLink(const QFileInfo &info) {
    return info.isSymLink() || info.isJunction();
}

/// 工作区登记里"这一份已经用完"的状态。`ready` / `running` / `copying` / `preparing`
/// 一律不算：它们要么还挂在活动事务上，要么没人说得清是不是还在用。
bool endedWorkspaceStatus(const QString &status) {
    return status == QLatin1String("committed") || status == QLatin1String("rolled_back") ||
           status == QLatin1String("cancelled") || status == QLatin1String("failed") ||
           status == QLatin1String("done") || status == QLatin1String("cleaned");
}

/// 盘点体积时同时记录文件名、大小和修改时间。相加消除枚举顺序差异，不读文件正文。
void measureTree(Item &item) {
    quint64 revision = 0;
    item.bytes = 0;
    QDirIterator it(item.path, QDir::Files | QDir::Hidden | QDir::System | QDir::NoSymLinks,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const QFileInfo info = it.fileInfo();
        item.bytes += info.size();
        revision += qHashMulti(0, it.filePath(), info.size(), info.lastModified().toMSecsSinceEpoch());
    }
    item.treeRevision = revision;
}

/// 一次扫描里两类备份都要问的那几本账：只读一遍，别每个条目各读一次。
struct Context {
    /// 修复事务记录读不出来（`AgentRepairTransactionStore::list()` 报了问题）：
    /// 不知道哪一份还挂在活动事务上，两类备份一条都不动。
    QString transactionProblem;
    /// 正占着实例的修复事务（`blocksInstance()`）。
    QSet<QString> repairBusyInstances;
    /// 挂着活动事务的工作区 id（`active()`）。
    QSet<QString> activeWorkspaces;
    /// 事务目录还在、状态不是 `committed` / `rolled_back` 的升级事务号（含记录读不动的）。
    QSet<QString> unfinishedUpgrades;
    QHash<QString, QString> finishedUpgrades;  ///< 事务号 → 实例目录名，仅已结束且能取锁的事务。
    /// 事务记录里 `snapshotZip` 指着的那个文件名（小写）：那一趟升级的回滚依据。
    QSet<QString> journalSnapshots;
};

QJsonObject readUpgrade(const QString &root, const QString &id) {
    QFile journal(root + QLatin1Char('/') + id + QStringLiteral("/journal.json"));
    if (!AppPaths::ordinaryMigrationPath(journal.fileName()) || !QFileInfo(journal).isFile() ||
        !journal.open(QIODevice::ReadOnly) || journal.size() > kJournalMaxBytes) return {};
    const auto json = QJsonDocument::fromJson(journal.read(kJournalMaxBytes + 1)).object();
    return json.value(QStringLiteral("transactionId")).toString() == id ? json : QJsonObject{};
}

bool upgradeEnded(const QJsonObject &json) {
    const QString state = json.value(QStringLiteral("state")).toString();
    return state == QLatin1String("committed") || state == QLatin1String("rolled_back");
}

Context buildContext(const QString &gameDir, const Options &options) {
    Context ctx;
    AgentRepairTransactionStore transactions(options.transactionRoot);
    QList<AgentRepairTransactionRecord> allTransactions;
    transactions.list(&allTransactions, &ctx.transactionProblem);
    if (ctx.transactionProblem.isEmpty()) {
        for (const AgentRepairTransactionRecord &record : allTransactions) {
            if (record.blocksInstance()) ctx.repairBusyInstances.insert(record.instanceId);
            if (!record.workspaceId.isEmpty() && record.active()) {
                ctx.activeWorkspaces.insert(record.workspaceId);
            }
        }
    }

    const QString root = upgradesRoot(gameDir);
    const QDir dir(root);
    if (!AppPaths::ordinaryMigrationPath(root) || !dir.exists()) return ctx;
    static const QRegularExpression idShape(QStringLiteral("^[A-Za-z0-9-]{1,80}$"));
    const QStringList ids =
        dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name);
    for (const QString &id : ids) {
        if (id == QLatin1String("core-staging")) continue;
        if (!idShape.match(id).hasMatch()) continue;
        const auto json = readUpgrade(root, id);
        const QString snapshot = json.value(QStringLiteral("snapshotZip")).toString();
        if (!snapshot.isEmpty()) ctx.journalSnapshots.insert(QFileInfo(snapshot).fileName().toLower());
        const QString instance = json.value(QStringLiteral("instanceId")).toString();
        bool finished = !instance.isEmpty() && upgradeEnded(json) &&
                        !isLink(QFileInfo(root + QLatin1Char('/') + id + QStringLiteral(".lock")));
        if (finished) {
            // 记录说结束了、锁却拿不到：这一趟还在跑（比如刚写完 committed 还没收尾）。
            QLockFile lock(root + QLatin1Char('/') + id + QStringLiteral(".lock"));
            lock.setStaleLockTime(0);
            if (lock.tryLock()) {
                lock.unlock();
            } else {
                finished = false;
            }
        }
        if (finished) ctx.finishedUpgrades.insert(id, instance);
        else ctx.unfinishedUpgrades.insert(id);
    }
    return ctx;
}

/// @p fileName 是不是 @p transactionId 那趟升级自己打的快照。认法和
/// `InstanceUpgrade::removeOrphanSnapshot()` 一把尺子：`.*-<事务号>(-<N>)?\.zip`。
bool belongsToUpgrade(const QString &fileName, const QString &transactionId) {
    const QRegularExpression name(QRegularExpression::anchoredPattern(
        QStringLiteral(".*-") + QRegularExpression::escape(transactionId) +
        QStringLiteral("(-\\d+)?\\.zip")));
    return name.match(fileName).hasMatch();
}

/// 这一份备份是程序自己做出来的（还原前、升级前、智能体写 / 修 / 装之前），
/// 还是用户点出来的（「创建快照」、让智能体 `backup.create`）。见头文件【两类备份的标记】。
bool programCreated(const BackupFiles::Manifest &manifest) {
    if (manifest.kind == BackupFiles::Kind::Files) {
        return manifest.trigger == AgentBackups::kTriggerWrite ||
               manifest.trigger == AgentBackups::kTriggerBeforeRestore ||
               manifest.trigger == AgentBackups::kTriggerRepair ||
               manifest.trigger == AgentBackups::kTriggerResourceInstall;
    }
    return manifest.safety;
}

/// 当前游戏目录里的实例目录名，长的在前（`a` 与 `a-b` 同时在时，名字归给真的写了它的那一个）。
QStringList instanceLabels(const QString &gameDir) {
    QStringList labels;
    const QDir versions(QDir(gameDir).filePath(QStringLiteral("versions")));
    const QFileInfoList dirs =
        versions.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name);
    for (const QFileInfo &info : dirs) {
        if (info.fileName().startsWith(QLatin1Char('.')) || isLink(info)) continue;
        labels.append(info.fileName());
    }
    std::sort(labels.begin(), labels.end(),
              [](const QString &a, const QString &b) { return a.size() > b.size(); });
    return labels;
}

bool instanceExists(const QString &gameDir, const QString &instanceId) {
    const QFileInfo info(QDir(gameDir).filePath(QStringLiteral("versions/") + instanceId));
    return info.isDir() && !isLink(info);
}

/// 这一份备份现在为什么不能动（空串 = 没人挡）。顺序就是判据的次序（#519）。
QString backupBlockReason(const Item &item, const Context &ctx, const Options &options) {
    if (options.backupBusy) {
        return QCoreApplication::translate("LauncherCacheJanitor", "备份或还原任务正在进行");
    }
    if (options.busyInstanceIds.contains(item.instanceId)) {
        return QCoreApplication::translate("LauncherCacheJanitor", "实例正在运行或正在被修改");
    }
    if (!ctx.transactionProblem.isEmpty()) {
        return QCoreApplication::translate("LauncherCacheJanitor", "无法读取修复事务记录");
    }
    if (ctx.repairBusyInstances.contains(item.instanceId)) {
        return QCoreApplication::translate("LauncherCacheJanitor", "实例有正在进行的智能体修复");
    }
    if (ctx.journalSnapshots.contains(item.id.toLower())) {
        return QCoreApplication::translate("LauncherCacheJanitor",
                                          "被升级事务引用，删除后那趟升级无法回滚");
    }
    for (const QString &id : ctx.unfinishedUpgrades) {
        if (belongsToUpgrade(item.id, id)) {
            return QCoreApplication::translate("LauncherCacheJanitor", "属于一个还没结束的升级事务");
        }
    }
    return QString();
}

QDateTime programBackupCutoff(const Options &options) {
    return QDateTime::currentDateTime().addDays(-qMax(0, options.programBackupRetentionDays));
}

bool isAged(const Item &item, const QDateTime &cutoff) {
    return item.lastTouched.isValid() && item.lastTouched <= cutoff;
}

void scanWorkspaces(const QString &gameDir, const Options &options, const Context &ctx,
                    QList<Item> *items) {
    AgentWorkspaceStore store(options.workspaceRecordsRoot, workspacesRoot(gameDir));
    QList<AgentWorkspaceRecord> records;
    if (!store.list(&records, nullptr)) return;

    // 事务记录读不出来就一律不动：不知道哪一份工作区还挂在活动事务上。
    const QDateTime cutoff =
        QDateTime::currentDateTimeUtc().addDays(-qMax(0, options.workspaceRetentionDays));
    for (const AgentWorkspaceRecord &record : records) {
        if (!samePath(store.workspaceRoot(record.id), record.rootPath) ||
            QDir::fromNativeSeparators(record.rootPath) != QDir::cleanPath(record.rootPath) ||
            !AppPaths::ordinaryMigrationPath(record.rootPath) || !QFileInfo(record.rootPath).isDir()) continue;
        Item item;
        item.category = Category::AgentWorkspace;
        item.id = record.id;
        item.instanceId = record.sourceInstanceId;
        item.path = record.rootPath;
        item.lastTouched = record.updatedAt.isValid() ? record.updatedAt : record.createdAt;
        if (!ctx.transactionProblem.isEmpty()) {
            item.reason = QStringLiteral("无法读取修复事务记录");  // i18n-ignore
        } else if (ctx.activeWorkspaces.contains(record.id)) {
            item.reason = QStringLiteral("修复事务还在进行");  // i18n-ignore
        } else if (!endedWorkspaceStatus(record.status)) {
            item.reason = QStringLiteral("工作区没有收尾记录");  // i18n-ignore
        } else {
            item.reclaimable = true;
            item.autoClean = item.lastTouched.isValid() && item.lastTouched <= cutoff;
        }
        if (item.reclaimable && options.measure) measureTree(item);
        items->append(item);
    }
}

void scanUpgradeRollback(const QString &gameDir, const Options &options, const Context &ctx,
                         QList<Item> *items) {
    if (options.backupBusy || !ctx.transactionProblem.isEmpty()) return;
    for (auto it = ctx.finishedUpgrades.cbegin(); it != ctx.finishedUpgrades.cend(); ++it) {
        const QString id = it.key();
        const QString instance = it.value();
        if (options.busyInstanceIds.contains(instance) || ctx.repairBusyInstances.contains(instance)) continue;
        const QString transactionDir = upgradesRoot(gameDir) + QLatin1Char('/') + id;
        for (const QString &part : {QStringLiteral("original"), QStringLiteral("replaced")}) {
            const QString path = transactionDir + QLatin1Char('/') + part;
            if (!AppPaths::ordinaryMigrationPath(path) || !QFileInfo(path).isDir()) continue;
            Item item;
            item.category = Category::UpgradeRollback;
            item.instanceId = instance;
            item.id = id;
            item.path = path;
            item.lastTouched = QFileInfo(path).lastModified();
            // 回滚数据：只有用户明确点名才删，自动档一律不碰。
            item.reclaimable = true;
            item.autoClean = false;
            if (options.measure) measureTree(item);
            items->append(item);
        }
    }
}

void scanStaging(const QString &gameDir, const Options &options, QList<Item> *items) {
    for (const QString &root : stagingRoots(gameDir)) {
        const QDir dir(root);
        if (!AppPaths::ordinaryMigrationPath(root) || !dir.exists()) continue;
        const QStringList names =
            dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name);
        for (const QString &name : names) {
            const QString path = dir.filePath(name);
            Item item;
            item.category = Category::StaleStaging;
            item.id = name;
            item.path = path;
            item.lastTouched = QFileInfo(path).lastModified();
            if (!isSafeWorkDir(root, path) || isLink(QFileInfo(path + QStringLiteral(".lock")))) {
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
            if (options.measure) measureTree(item);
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

/// `cache/backups/instances/*.zip`（#519）。只按文件名认：读一份 zip 清单要起一次
/// PowerShell，清单校验留给 `removeItem()` 删之前做那一次。
void scanInstanceSnapshots(const QString &gameDir, const Options &options, const Context &ctx,
                           QList<Item> *items) {
    const QDir dir(snapshotsRoot(gameDir));
    if (!dir.exists()) return;
    const QStringList labels = instanceLabels(gameDir);
    const QDateTime cutoff = programBackupCutoff(options);
    const QFileInfoList entries =
        dir.entryInfoList({QStringLiteral("*.zip")}, QDir::Files | QDir::Hidden, QDir::Name);
    for (const QFileInfo &info : entries) {
        Item item;
        item.category = Category::InstanceSnapshot;
        item.id = info.fileName();
        item.path = info.absoluteFilePath();
        item.lastTouched = info.lastModified();
        item.bytes = options.measure ? info.size() : 0;
        if (isLink(info)) {
            item.reason = QCoreApplication::translate("LauncherCacheJanitor", "是链接，不碰");
            items->append(item);
            continue;
        }
        BackupFiles::ParsedBackupName parsed;
        for (const QString &label : labels) {
            parsed = BackupFiles::parseBackupFileName(item.id, BackupFiles::backupFilePrefix(label));
            if (parsed.matched) {
                item.instanceId = label;
                break;
            }
        }
        if (item.instanceId.isEmpty()) {
            item.reason = QCoreApplication::translate(
                "LauncherCacheJanitor", "无法识别该快照（文件名不符合本启动器的格式，或所属实例已不存在）");
            items->append(item);
            continue;
        }
        item.programCreated = parsed.safety;
        item.reason = backupBlockReason(item, ctx, options);
        if (item.reason.isEmpty()) {
            item.reclaimable = true;
            item.autoClean = options.autoCleanProgramBackups && item.programCreated &&
                             isAged(item, cutoff);
        }
        items->append(item);
    }
}

/// `cache/backups/files/<备份 id>/`（#519）。清单是目录里那份普通 JSON，读它不起进程，
/// 而实例 / 会话 / 触发者都只记在清单里，所以这一类扫的时候就读。
void scanAgentFilesBackups(const QString &gameDir, const Options &options, const Context &ctx,
                           QList<Item> *items) {
    const QDir dir(filesBackupsRoot(gameDir));
    if (!dir.exists()) return;
    const QDateTime cutoff = programBackupCutoff(options);
    QList<Item> found;
    const QFileInfoList entries =
        dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden, QDir::Name);
    for (const QFileInfo &info : entries) {
        // `.pending-` 是正在写的暂存：列表与清理都不认它。
        if (info.fileName().contains(QLatin1String(".pending-"))) continue;
        Item item;
        item.category = Category::AgentFilesBackup;
        item.id = info.fileName();
        item.path = info.absoluteFilePath();
        item.lastTouched = info.lastModified();
        if (isLink(info) || isLink(QFileInfo(QDir(item.path).filePath(BackupFiles::manifestEntryName())))) {
            item.reason = QCoreApplication::translate("LauncherCacheJanitor", "是链接，不碰");
            found.append(item);
            continue;
        }
        const QUuid uuid(item.id);
        if (uuid.isNull() || uuid.toString(QUuid::WithoutBraces) != item.id.toLower()) {
            item.reason = QCoreApplication::translate("LauncherCacheJanitor", "不是备份 id");
            found.append(item);
            continue;
        }
        bool readable = false;
        const BackupFiles::Manifest manifest =
            BackupFiles::readManifest(item.path, &readable, nullptr);
        if (!readable) {
            item.reason = QCoreApplication::translate("LauncherCacheJanitor", "无法读取清单");
            found.append(item);
            continue;
        }
        if (manifest.kind != BackupFiles::Kind::Files) {
            item.reason = QCoreApplication::translate("LauncherCacheJanitor", "不是文件备份");
            found.append(item);
            continue;
        }
        if (manifest.sourceInstanceId.isEmpty() ||
            !instanceExists(gameDir, manifest.sourceInstanceId)) {
            item.reason = QCoreApplication::translate(
                "LauncherCacheJanitor", "无法识别该备份（所属实例已不存在）");
            found.append(item);
            continue;
        }
        item.instanceId = manifest.sourceInstanceId;
        item.programCreated = programCreated(manifest);
        // 落盘时间取清单里记的那一份（`createdAt`）；清单没记才退回目录的修改时间。
        if (manifest.createdAt.isValid()) item.lastTouched = manifest.createdAt;
        item.reason = backupBlockReason(item, ctx, options);
        if (item.reason.isEmpty() && !options.protectedSessionId.isEmpty() &&
            manifest.sessionId == options.protectedSessionId) {
            item.reason = QCoreApplication::translate("LauncherCacheJanitor",
                                                      "属于正在进行的智能体会话");
        }
        if (item.reason.isEmpty()) {
            item.reclaimable = true;
            item.autoClean = options.autoCleanProgramBackups && item.programCreated &&
                             isAged(item, cutoff);
        } else {
            item.bytes = 0;
        }
        if (item.reclaimable && options.measure) measureTree(item);
        found.append(item);
    }
    // 每个实例最新 `filesExemptNewest` 份不自动删（沿用 pruneFilesBackups 的 exemptNewest）：
    // 自动删掉一份智能体备份 = 那次写入 / 修复 / 安装再也撤销不了。
    const int exempt = qMax(0, options.filesExemptNewest);
    if (exempt > 0) {
        QHash<QString, QList<Item *>> byInstance;
        for (Item &item : found) {
            if (item.reclaimable) byInstance[item.instanceId].append(&item);
        }
        for (auto it = byInstance.begin(); it != byInstance.end(); ++it) {
            QList<Item *> &group = it.value();
            std::stable_sort(group.begin(), group.end(), [](const Item *a, const Item *b) {
                if (a->lastTouched != b->lastTouched) return a->lastTouched > b->lastTouched;
                return a->id > b->id;
            });
            for (int i = 0; i < group.size() && i < exempt; ++i) group.at(i)->autoClean = false;
        }
    }
    items->append(found);
}

const Item *findRequested(const QList<Item> &requested, const QString &path) {
    for (const Item &item : requested) {
        if (samePath(item.path, path)) return &item;
    }
    return nullptr;
}

bool removeItem(const QString &gameDir, const Options &options, const Item &item, QString *problem) {
    // 盘点与确认之间父目录也可能被换成链接。递归删除器只负责从目标向下的边界。
    if (!AppPaths::ordinaryMigrationPath(item.path)) return false;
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
        // 拿锁前读到的结束状态可能已被下一次回滚覆盖。
        const auto journal = readUpgrade(root, transactionId);
        if (!upgradeEnded(journal) || journal.value(QStringLiteral("instanceId")).toString() != item.instanceId ||
            !AppPaths::ordinaryMigrationPath(item.path) || QFileInfo(item.path).lastModified() != item.lastTouched)
            return false;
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
    case Category::InstanceSnapshot: {
        // 清单校验放在这里、删之前做那一次（读一份 zip 清单要起一次 PowerShell）。
        const QFileInfo info(item.path);
        const auto refuse = [problem](const QString &text) {
            if (problem != nullptr) *problem = text;
            return false;
        };
        if (!samePath(info.absolutePath(), snapshotsRoot(gameDir)) || !info.isFile() ||
            isLink(info)) {
            return refuse(QStringLiteral("快照不在预期位置"));  // i18n-ignore
        }
        bool readable = false;
        const BackupFiles::Manifest manifest =
            BackupFiles::readManifest(item.path, &readable, nullptr);
        if (!readable) return refuse(QStringLiteral("无法读取清单"));  // i18n-ignore
        if (manifest.kind != BackupFiles::Kind::Instance) {
            return refuse(QStringLiteral("不是实例快照"));  // i18n-ignore
        }
        if (manifest.root.compare(item.instanceId, Qt::CaseInsensitive) != 0) {
            return refuse(QStringLiteral("清单里的目录名对不上文件名"));  // i18n-ignore
        }
        // 文件名里的安全记号和清单里的 `safety` 说的是同一件事；对不上就是认不出。
        if (!AppPaths::ordinaryMigrationPath(item.path) || QFileInfo(item.path).lastModified() != item.lastTouched)
            return false;
        if (manifest.safety != item.programCreated) {
            return refuse(QStringLiteral("文件名与清单对不上"));  // i18n-ignore
        }
        const bool removed = QFile::remove(item.path) || !QFileInfo::exists(item.path);
        if (!removed && problem != nullptr) {
            *problem = QStringLiteral("快照删不掉，可能仍被占用");  // i18n-ignore
        }
        return removed;
    }
    case Category::AgentFilesBackup: {
        const QFileInfo info(item.path);
        const auto refuse = [problem](const QString &text) {
            if (problem != nullptr) *problem = text;
            return false;
        };
        if (!samePath(info.absolutePath(), filesBackupsRoot(gameDir)) || !info.isDir() ||
            isLink(info) || isLink(QFileInfo(QDir(item.path).filePath(BackupFiles::manifestEntryName()))) ||
            info.fileName().contains(QLatin1String(".pending-"))) {
            return refuse(QStringLiteral("备份目录不在预期位置"));  // i18n-ignore
        }
        bool readable = false;
        const BackupFiles::Manifest manifest =
            BackupFiles::readManifest(item.path, &readable, nullptr);
        if (!readable || manifest.kind != BackupFiles::Kind::Files ||
            manifest.sourceInstanceId != item.instanceId ||
            programCreated(manifest) != item.programCreated) {
            return refuse(QStringLiteral("无法读取清单或与扫描时不一致"));  // i18n-ignore
        }
        if (!AppPaths::ordinaryMigrationPath(item.path)) return false;
        const bool removed =
            removeTreeWithoutFollowingLinks(item.path) || !QFileInfo::exists(item.path);
        if (!removed && problem != nullptr) {
            *problem = QStringLiteral("备份目录删不掉，可能仍被占用");  // i18n-ignore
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
    if (gameDir.isEmpty() || !AppPaths::ordinaryMigrationPath(cacheRoot(gameDir))) return items;
    const Context ctx = buildContext(gameDir, options);
    if (AppPaths::ordinaryMigrationPath(workspacesRoot(gameDir))) scanWorkspaces(gameDir, options, ctx, &items);
    scanUpgradeRollback(gameDir, options, ctx, &items);
    scanStaging(gameDir, options, &items);
    if (AppPaths::ordinaryMigrationPath(reportsRoot(gameDir))) scanReports(gameDir, options, &items);
    // 不能安全读取升级记录时，也无法判断哪些快照仍被事务引用。
    if (AppPaths::ordinaryMigrationPath(upgradesRoot(gameDir)) &&
        AppPaths::ordinaryMigrationPath(snapshotsRoot(gameDir))) scanInstanceSnapshots(gameDir, options, ctx, &items);
    if (AppPaths::ordinaryMigrationPath(filesBackupsRoot(gameDir))) scanAgentFilesBackups(gameDir, options, ctx, &items);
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
        if (!wanted || !wanted->reclaimable || wanted->category != item.category || wanted->id != item.id ||
            wanted->instanceId != item.instanceId || wanted->programCreated != item.programCreated ||
            wanted->lastTouched != item.lastTouched) continue;
        if (!AppPaths::ordinaryMigrationPath(item.path)) continue;
        if (wanted->treeRevision) {
            Item measured = item;
            measureTree(measured);
            if (measured.bytes != wanted->bytes || measured.treeRevision != wanted->treeRevision) continue;
        } else if (options.measure && (item.category == Category::OldReport ||
                                      item.category == Category::InstanceSnapshot) &&
                   QFileInfo(item.path).size() != wanted->bytes) continue;
        // 自动档：重扫后必须仍然是自动档（这期间被事务引用了、被占用了就不删）。
        if (rescan.autoPass && !item.autoClean) continue;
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
    scanOptions.autoPass = true;
    QList<Item> wanted;
    for (const Item &item : scan(gameDir, scanOptions)) {
        if (item.autoClean) wanted.append(item);
    }
    return clean(gameDir, wanted, scanOptions);
}

PromptPlan planForPrompt(const QList<Item> &items) {
    PromptPlan plan;
    for (const Item &item : items) {
        const bool backup = item.category == Category::InstanceSnapshot ||
                            item.category == Category::AgentFilesBackup;
        if (!item.reclaimable) {
            if (backup) plan.skipped.append(item);
            continue;
        }
        switch (item.category) {
        case Category::AgentWorkspace:
        case Category::StaleStaging:
        case Category::OldReport:
            plan.safe.append(item);
            break;
        case Category::InstanceSnapshot:
            plan.snapshots.append(item);
            break;
        case Category::AgentFilesBackup:
            plan.filesBackups.append(item);
            break;
        case Category::UpgradeRollback:
            plan.rollback.append(item);
            break;
        }
    }
    return plan;
}

QList<QList<Item>> PromptPlan::order() const {
    return {safe, snapshots, filesBackups, rollback};
}

QString categoryLabel(Category category) {
    switch (category) {
    case Category::AgentWorkspace:
        return QCoreApplication::translate("LauncherCacheJanitor", "智能体工作区副本");
    case Category::UpgradeRollback:
        return QCoreApplication::translate("LauncherCacheJanitor", "升级回滚数据");
    case Category::StaleStaging:
        return QCoreApplication::translate("LauncherCacheJanitor", "过期暂存");
    case Category::OldReport:
        return QCoreApplication::translate("LauncherCacheJanitor", "旧操作报告");
    case Category::InstanceSnapshot:
        return QCoreApplication::translate("LauncherCacheJanitor", "实例快照");
    case Category::AgentFilesBackup:
        return QCoreApplication::translate("LauncherCacheJanitor", "智能体文件备份");
    }
    return QString();
}

}  // namespace LauncherCacheJanitor
