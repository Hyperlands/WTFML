/**
 * @file LauncherCacheJanitorTests.cpp
 * @brief 缓存清理（#471）：判据、只删点名的、启动保守档、未知目录不碰。
 */

#include "Support.hpp"

#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentWorkspaceStore.hpp"
#include "operations/LauncherCacheJanitor.hpp"
#include "util/AppPaths.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QUuid>

namespace {

const LauncherCacheJanitor::Item *itemFor(const QList<LauncherCacheJanitor::Item> &items,
                                          const QString &path) {
    for (const LauncherCacheJanitor::Item &item : items) {
        if (QString::compare(QDir::cleanPath(item.path), QDir::cleanPath(path),
                             Qt::CaseInsensitive) == 0) {
            return &item;
        }
    }
    return nullptr;
}

int countOf(const QList<LauncherCacheJanitor::Item> &items, LauncherCacheJanitor::Category category) {
    int count = 0;
    for (const LauncherCacheJanitor::Item &item : items) {
        if (item.category == category) ++count;
    }
    return count;
}

}  // namespace

void runLauncherCacheJanitorTests() {
    QTemporaryDir temp;
    check(temp.isValid(), "缓存清理：临时目录可建");
    if (!temp.isValid()) return;

    const QString gameDir = temp.filePath(QStringLiteral("game"));
    const QString recordsRoot = temp.filePath(QStringLiteral("records"));
    const QString transactionRoot = temp.filePath(QStringLiteral("transactions"));
    const QString cache = AppPaths::launcherCacheDirFor(gameDir);
    const QString workspacesRoot = cache + QStringLiteral("/agent-workspaces");
    const QString stagingRoot = cache + QStringLiteral("/loader-work");
    const QString reportsRoot = cache + QStringLiteral("/operation-reports");
    const QString upgradesRoot = cache + QStringLiteral("/instance-upgrades");

    LauncherCacheJanitor::Options options;
    options.workspaceRecordsRoot = recordsRoot;
    options.transactionRoot = transactionRoot;
    options.staleStagingMs = 0;  // 夹具刚建出来就算过期，省掉改文件时间
    options.workspaceRetentionDays = 7;
    options.reportKeepCount = 1;

    AgentWorkspaceStore store(recordsRoot, workspacesRoot);

    // 造一份工作区：登记 + 物理目录里的一个文件 + 指定状态与"多久之前收的尾"。
    const auto makeWorkspace = [&](const QString &status, int ageDays) {
        AgentWorkspaceRecord record;
        record.id = AgentWorkspaceStore::newId();
        record.sourceInstanceId = QStringLiteral("1.20.1-forge");
        record.versionId = AgentWorkspaceStore::newVersionId(record.id);
        record.rootPath = store.workspaceRoot(record.id);
        record.status = status;
        QString problem;
        if (!store.create(record, &problem)) return QString();
        writeFileAt(record.rootPath + QStringLiteral("/versions/") + record.versionId +
                        QStringLiteral("/marker.txt"),
                    QByteArray("workspace-bytes"));
        writeFileAt(store.logsDir(record.id) + QStringLiteral("/launch-1.log"), QByteArray("log"));
        record.createdAt = QDateTime::currentDateTimeUtc().addDays(-ageDays);
        record.updatedAt = record.createdAt;
        QFile file(store.recordPath(record.id));
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return QString();
        file.write(QJsonDocument(record.toJson()).toJson());
        file.close();
        return record.id;
    };

    const QString oldId = makeWorkspace(QStringLiteral("committed"), 30);
    const QString freshId = makeWorkspace(QStringLiteral("done"), 0);
    const QString activeId = makeWorkspace(QStringLiteral("ready"), 30);
    const QString openId = makeWorkspace(QStringLiteral("ready"), 30);
    check(!oldId.isEmpty() && !freshId.isEmpty() && !activeId.isEmpty() && !openId.isEmpty(),
          "缓存清理：四份工作区夹具建好");
    if (oldId.isEmpty() || freshId.isEmpty() || activeId.isEmpty() || openId.isEmpty()) return;

    // 活动事务：它的工作区一根手指都不碰。
    AgentRepairTransactionStore transactions(transactionRoot);
    AgentRepairTransactionRecord transaction;
    transaction.id = AgentRepairTransactionStore::newId();
    transaction.instanceId = QStringLiteral("1.20.1-forge");
    transaction.workspaceId = activeId;
    transaction.state = QStringLiteral("ready");
    QString problem;
    check(transactions.create(transaction, &problem), "缓存清理：活动事务登记成功", problem);

    // 过期暂存（UUID 名字）与一个不是本模块的目录。
    const QString stagingId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString stagingPath = stagingRoot + QLatin1Char('/') + stagingId;
    writeFileAt(stagingPath + QStringLiteral("/marker.txt"), QByteArray("staging-bytes"));
    const QString foreignStaging = stagingRoot + QStringLiteral("/not-a-uuid");
    writeFileAt(foreignStaging + QStringLiteral("/marker.txt"), QByteArray("foreign"));

    // 没有登记的工作区目录：谁也不认它。
    const QString orphanWorkspace = workspacesRoot + QStringLiteral("/ws-orphan");
    writeFileAt(orphanWorkspace + QStringLiteral("/marker.txt"), QByteArray("orphan"));

    // 三份报告，保留最近一份。
    writeFileAt(reportsRoot + QStringLiteral("/a.json"), QByteArray("{}"));
    writeFileAt(reportsRoot + QStringLiteral("/b.json"), QByteArray("{}"));
    writeFileAt(reportsRoot + QStringLiteral("/c.json.failure.txt"), QByteArray("boom"));

    // 原地升级的回滚材料（已提交）与一份没走到头的事务。
    const QString committedTxn = QStringLiteral("upgrade-tx-1");
    const QString committedDir = upgradesRoot + QLatin1Char('/') + committedTxn;
    writeFileAt(committedDir + QStringLiteral("/journal.json"),
                QJsonDocument(QJsonObject{{QStringLiteral("transactionId"), committedTxn},
                                         {QStringLiteral("instanceId"), QStringLiteral("1.20.1-forge")},
                                         {QStringLiteral("state"), QStringLiteral("committed")}})
                    .toJson());
    writeFileAt(committedDir + QStringLiteral("/original/marker.txt"), QByteArray("original"));
    writeFileAt(committedDir + QStringLiteral("/replaced/marker.txt"), QByteArray("replaced"));
    const QString pendingTxn = QStringLiteral("upgrade-tx-2");
    const QString pendingDir = upgradesRoot + QLatin1Char('/') + pendingTxn;
    writeFileAt(pendingDir + QStringLiteral("/journal.json"),
                QJsonDocument(QJsonObject{{QStringLiteral("transactionId"), pendingTxn},
                                         {QStringLiteral("instanceId"), QStringLiteral("1.20.1-forge")},
                                         {QStringLiteral("state"), QStringLiteral("prepared")}})
                    .toJson());
    writeFileAt(pendingDir + QStringLiteral("/original/marker.txt"), QByteArray("pending"));

    const QList<LauncherCacheJanitor::Item> items = LauncherCacheJanitor::scan(gameDir, options);
    check(!items.isEmpty(), "缓存清理：扫出条目");
    check(!LauncherCacheJanitor::categoryLabel(LauncherCacheJanitor::Category::AgentWorkspace).isEmpty(),
          "缓存清理：类别有名字");

    const QString oldRoot = store.workspaceRoot(oldId);
    const QString freshRoot = store.workspaceRoot(freshId);
    const QString activeRoot = store.workspaceRoot(activeId);
    const QString openRoot = store.workspaceRoot(openId);

    const auto *oldItem = itemFor(items, oldRoot);
    check(oldItem != nullptr && oldItem->reclaimable && oldItem->autoClean && oldItem->bytes > 0,
          "缓存清理：已结束且过保留期的工作区可回收，自动档会删");
    const auto *freshItem = itemFor(items, freshRoot);
    check(freshItem != nullptr && freshItem->reclaimable && !freshItem->autoClean,
          "缓存清理：刚收尾的工作区可回收，自动档不删");
    const auto *activeItem = itemFor(items, activeRoot);
    check(activeItem != nullptr && !activeItem->reclaimable && !activeItem->reason.isEmpty(),
          "缓存清理：活动事务的工作区不动");
    const auto *openItem = itemFor(items, openRoot);
    check(openItem != nullptr && !openItem->reclaimable,
          "缓存清理：没有收尾记录的工作区不动");
    check(itemFor(items, orphanWorkspace) == nullptr, "缓存清理：没有登记的工作区目录不认");

    const auto *stagingItem = itemFor(items, stagingPath);
    check(stagingItem != nullptr && stagingItem->reclaimable && stagingItem->autoClean,
          "缓存清理：过期暂存可回收");
    const auto *foreignItem = itemFor(items, foreignStaging);
    check(foreignItem != nullptr && !foreignItem->reclaimable,
          "缓存清理：不是 UUID 的目录不动");

    check(countOf(items, LauncherCacheJanitor::Category::OldReport) == 2,
          "缓存清理：报告只留最近一份");
    const auto *committedOriginal = itemFor(items, committedDir + QStringLiteral("/original"));
    const auto *committedReplaced = itemFor(items, committedDir + QStringLiteral("/replaced"));
    check(committedOriginal != nullptr && committedReplaced != nullptr,
          "缓存清理：已提交事务的回滚材料列出来");
    check(committedOriginal != nullptr && !committedOriginal->autoClean,
          "缓存清理：回滚材料自动档不删");
    check(itemFor(items, pendingDir + QStringLiteral("/original")) == nullptr,
          "缓存清理：没走到头的事务不动");

    // 启动保守档：只删「确定没人要」的那两份。
    const LauncherCacheJanitor::CleanResult autoResult =
        LauncherCacheJanitor::autoClean(gameDir, options);
    check(autoResult.failed.isEmpty(), "缓存清理：自动档没有删不掉的");
    check(autoResult.removed.size() == 2, "缓存清理：自动档只删过期工作区与过期暂存",
          QString::number(autoResult.removed.size()));
    check(!QFileInfo::exists(oldRoot), "缓存清理：过期工作区的物理目录已删");
    check(QFileInfo::exists(store.recordPath(oldId)) &&
              QFileInfo::exists(store.logsDir(oldId) + QStringLiteral("/launch-1.log")),
          "缓存清理：登记与运行日志留着");
    check(!QFileInfo::exists(stagingPath), "缓存清理：过期暂存已删");
    check(QFileInfo::exists(freshRoot) && QFileInfo::exists(activeRoot) &&
              QFileInfo::exists(openRoot),
          "缓存清理：其余工作区一个字节没动");
    check(QFileInfo::exists(orphanWorkspace + QStringLiteral("/marker.txt")) &&
              QFileInfo::exists(foreignStaging + QStringLiteral("/marker.txt")),
          "缓存清理：未知目录不碰");
    check(QFileInfo::exists(committedDir + QStringLiteral("/original/marker.txt")) &&
              QFileInfo::exists(pendingDir + QStringLiteral("/original/marker.txt")),
          "缓存清理：回滚材料与未收尾事务都不碰");

    // 只删点名的：清单里没有的路径一个字节都不动。
    LauncherCacheJanitor::Item stray;
    stray.category = LauncherCacheJanitor::Category::OldReport;
    stray.path = temp.filePath(QStringLiteral("stray.json"));
    writeFileAt(stray.path, QByteArray("{}"));
    QList<LauncherCacheJanitor::Item> strayRequest;
    strayRequest.append(stray);
    const LauncherCacheJanitor::CleanResult strayResult =
        LauncherCacheJanitor::clean(gameDir, strayRequest, options);
    check(strayResult.removed.isEmpty() && strayResult.failed.isEmpty() &&
              QFileInfo::exists(stray.path),
          "缓存清理：清单外的路径不删");

    // 回滚材料由用户点名才删。
    QList<LauncherCacheJanitor::Item> rollbackRequest;
    for (const LauncherCacheJanitor::Item &item : items) {
        if (item.category == LauncherCacheJanitor::Category::UpgradeRollback) {
            rollbackRequest.append(item);
        }
    }
    const LauncherCacheJanitor::CleanResult rollbackResult =
        LauncherCacheJanitor::clean(gameDir, rollbackRequest, options);
    check(rollbackResult.failed.isEmpty() && rollbackResult.removed.size() == 2 &&
              rollbackResult.freedBytes > 0,
          "缓存清理：点名的回滚材料删掉并算出释放量");
    check(!QFileInfo::exists(committedDir + QStringLiteral("/original")) &&
              !QFileInfo::exists(committedDir + QStringLiteral("/replaced")),
          "缓存清理：回滚材料已删");
    check(QFileInfo::exists(pendingDir + QStringLiteral("/original/marker.txt")),
          "缓存清理：没走到头的事务仍然不动");

    // 手动点名一份「可回收但自动档不删」的工作区。
    const QList<LauncherCacheJanitor::Item> rescan = LauncherCacheJanitor::scan(gameDir, options);
    const auto *freshAgain = itemFor(rescan, freshRoot);
    check(freshAgain != nullptr && freshAgain->reclaimable, "缓存清理：重扫后仍在清单里");
    if (freshAgain != nullptr) {
        QList<LauncherCacheJanitor::Item> freshRequest;
        freshRequest.append(*freshAgain);
        const LauncherCacheJanitor::CleanResult freshResult =
            LauncherCacheJanitor::clean(gameDir, freshRequest, options);
        check(freshResult.removed.size() == 1 && !QFileInfo::exists(freshRoot),
              "缓存清理：点名的工作区删掉");
        check(QFileInfo::exists(activeRoot), "缓存清理：活动事务的工作区仍然在");
    }
}
