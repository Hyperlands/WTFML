/**
 * @file LauncherCacheJanitorTests.cpp
 * @brief 缓存清理（#471）：判据、只删点名的、启动保守档、未知目录不碰。
 *        备份那两类（#519）：逐条判据、程序自建标记、保留期与自动档、清单校验在删之前。
 */

#include "Support.hpp"

#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentWorkspaceStore.hpp"
#include "manage/BackupFiles.hpp"
#include "operations/LauncherCacheJanitor.hpp"
#include "util/AppPaths.hpp"
#include "util/ZipUtil.hpp"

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

/// 造一份真的实例快照 zip：清单躺在 zip 根上，另带一个文件条目。`kind` / `root` / `safety`
/// 可以故意给错，用来钉「清单校验在删之前」那几条。
bool makeSnapshotZip(const QString &path, const QString &label, bool safety,
                     BackupFiles::Kind kind = BackupFiles::Kind::Instance,
                     const QString &root = QString()) {
    BackupFiles::Manifest manifest;
    manifest.kind = kind;
    manifest.root = root.isEmpty() ? label : root;
    manifest.label = label;
    manifest.sourceInstanceId = label;
    manifest.complete = true;
    manifest.safety = safety;
    manifest.createdAt = QDateTime::currentDateTime();
    manifest.files.append(
        {QStringLiteral("marker.txt"), 4, BackupFiles::sha1Of(QByteArrayLiteral("data"))});
    manifest.totalBytes = 4;
    QTemporaryDir src(QFileInfo(path).absolutePath() + QStringLiteral("/.src-XXXXXX"));
    if (!src.isValid()) return false;
    writeFileAt(src.filePath(QStringLiteral("manifest.json")), BackupFiles::manifestToJson(manifest));
    writeFileAt(src.filePath(QStringLiteral("marker.txt")), QByteArrayLiteral("data"));
    QString error;
    return ZipUtil::createZip(
        path,
        {{BackupFiles::manifestEntryName(), src.filePath(QStringLiteral("manifest.json"))},
         {manifest.root + QStringLiteral("/marker.txt"), src.filePath(QStringLiteral("marker.txt"))}},
        &error);
}

/// 造一份 Files 备份目录（清单 + 一个文件），回它的目录路径。
QString makeFilesBackup(const QString &filesRoot, const QString &instanceId, const QString &trigger,
                        const QString &sessionId, const QDateTime &createdAt) {
    const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    BackupFiles::Manifest manifest;
    manifest.kind = BackupFiles::Kind::Files;
    manifest.root = QStringLiteral("files");
    manifest.label = instanceId;
    manifest.sourceInstanceId = instanceId;
    manifest.createdAt = createdAt;
    manifest.trigger = trigger;
    manifest.sessionId = sessionId;
    manifest.files.append(
        {QStringLiteral("config/a.txt"), 4, BackupFiles::sha1Of(QByteArrayLiteral("data"))});
    manifest.totalBytes = 4;
    const QString dir = filesRoot + QLatin1Char('/') + id;
    writeFileAt(dir + QStringLiteral("/") + BackupFiles::manifestEntryName(),
                BackupFiles::manifestToJson(manifest));
    writeFileAt(dir + QStringLiteral("/files/config/a.txt"), QByteArrayLiteral("data"));
    return dir;
}

void writeUpgradeJournal(const QString &upgradesRoot, const QString &id, const QString &instanceId,
                         const QString &state, const QString &snapshotZip) {
    writeFileAt(upgradesRoot + QLatin1Char('/') + id + QStringLiteral("/journal.json"),
                QJsonDocument(QJsonObject{{QStringLiteral("schema"), 1},
                                         {QStringLiteral("transactionId"), id},
                                         {QStringLiteral("instanceId"), instanceId},
                                         {QStringLiteral("state"), state},
                                         {QStringLiteral("snapshotZip"), snapshotZip}})
                    .toJson());
}

bool blockedWithReason(const LauncherCacheJanitor::Item *item) {
    return item != nullptr && !item->reclaimable && !item->autoClean && !item->reason.isEmpty();
}

/// #519：实例快照与智能体 Files 备份那两类。逐条判据一条一个断言。
void runBackupCacheJanitorTests() {
    using LauncherCacheJanitor::Category;
    using LauncherCacheJanitor::Item;
    using LauncherCacheJanitor::Options;

    // ---------- 文件名的形状（`BackupFiles::parseBackupFileName`）----------
    {
        const QString prefix = BackupFiles::backupFilePrefix(QStringLiteral("instA"));
        const auto plain = BackupFiles::parseBackupFileName(
            QStringLiteral("instA-2026-12-01-100000.zip"), prefix);
        const auto safety = BackupFiles::parseBackupFileName(
            QStringLiteral("instA-before-restore-2026-12-02-100000.zip"), prefix);
        const auto legacy = BackupFiles::parseBackupFileName(
            QStringLiteral("instA-恢复前-2026-12-02-100000.zip"), prefix);  // i18n-ignore
        const auto upgrade = BackupFiles::parseBackupFileName(
            QStringLiteral("instA-before-restore-2026-12-03-100000-4f3e7857-df34-46a0-af84-6b77b18f8d92.zip"),
            prefix);
        const auto collided = BackupFiles::parseBackupFileName(
            QStringLiteral("instA-2026-12-03-100000-2.zip"), prefix);
        check(plain.matched && !plain.safety && plain.suffix.isEmpty() &&
                  plain.stamp == QDateTime::fromString(QStringLiteral("2026-12-01-100000"),
                                                      QStringLiteral("yyyy-MM-dd-HHmmss")),
              "备份清理：`<前缀><时间戳>.zip` 认得出，时间戳按名字里那串算");
        check(safety.matched && safety.safety && legacy.matched && legacy.safety,
              "备份清理：安全记号（含历史前缀）认得出，是程序自己做的那一份");
        check(upgrade.matched && upgrade.safety &&
                  upgrade.suffix == QStringLiteral("4f3e7857-df34-46a0-af84-6b77b18f8d92"),
              "备份清理：原地升级那份多一段 `-<事务号>` 也认得出");
        check(collided.matched && collided.suffix == QStringLiteral("2"),
              "备份清理：`writeBackup()` 同秒撞名多一段 `-N` 也认得出");
        const QStringList junk{QStringLiteral("instA-2026-13-45-999999.zip"),
                              QStringLiteral("instA-20261201-100000.zip"),
                              QStringLiteral("instA-2026-12-01-100000.txt"),
                              QStringLiteral("instB-2026-12-01-100000.zip"),
                              QStringLiteral("instA-2026-12-01-100000-中文.zip"),
                              QStringLiteral("instA-2026-12-01-100000-.zip"),
                              QStringLiteral("instA.zip")};
        bool anyMatched = false;
        for (const QString &name : junk) {
            anyMatched = anyMatched || BackupFiles::parseBackupFileName(name, prefix).matched;
        }
        check(!anyMatched, "备份清理：时间戳不合法、别的实例、别的后缀、认不出的后缀一律认不出",
              junk.join(QLatin1Char('|')));
    }

    // ---------- 第一段：只扫不删，逐条判据 ----------
    QTemporaryDir temp;
    check(temp.isValid(), "备份清理：临时目录可建");
    if (!temp.isValid()) return;

    const QString gameDir = temp.filePath(QStringLiteral("game"));
    const QString recordsRoot = temp.filePath(QStringLiteral("records"));
    const QString transactionRoot = temp.filePath(QStringLiteral("transactions"));
    const QString cache = AppPaths::launcherCacheDirFor(gameDir);
    const QString snapshots = cache + QStringLiteral("/backups/instances");
    const QString filesRoot = cache + QStringLiteral("/backups/files");
    const QString upgradesRoot = cache + QStringLiteral("/instance-upgrades");
    const QDateTime now = QDateTime::currentDateTime();

    writeFileAt(gameDir + QStringLiteral("/versions/instA/marker.txt"), QByteArray("a"));
    writeFileAt(gameDir + QStringLiteral("/versions/instB/marker.txt"), QByteArray("b"));
    writeFileAt(gameDir + QStringLiteral("/versions/.wtfml/keep.txt"), QByteArray("x"));

    // instA：用户点的一份、还原前自动的一份、事务记录引用的一份、没结束的事务自己打的一份、
    // 事务目录已经不存在的孤儿（issue 里那 8.5 GiB 的那种）。
    const QString userA = snapshots + QStringLiteral("/instA-2026-12-01-100000.zip");
    const QString safetyA = snapshots + QStringLiteral("/instA-before-restore-2026-12-02-100000.zip");
    const QString upgradeA =
        snapshots + QStringLiteral("/instA-before-restore-2026-12-03-100000-txn-committed.zip");
    const QString pendingA =
        snapshots + QStringLiteral("/instA-before-restore-2026-12-04-100000-txn-pending.zip");
    const QString orphanA =
        snapshots + QStringLiteral("/instA-before-restore-2026-12-05-100000-txn-gone.zip");
    // instB：用户点的一份、还原前自动的一份 + 撞名那一份（被改名后的 journal 指着）、
    // 三份清单对不上的、以及两份名字认不出的。
    const QString userB = snapshots + QStringLiteral("/instB-2026-12-06-100000.zip");
    const QString safetyB = snapshots + QStringLiteral("/instB-before-restore-2026-12-07-100000.zip");
    const QString safetyB2 = snapshots + QStringLiteral("/instB-before-restore-2026-12-07-100000-2.zip");
    const QString wrongKind = snapshots + QStringLiteral("/instB-2026-12-08-100000.zip");
    const QString wrongRoot = snapshots + QStringLiteral("/instB-2026-12-09-100000.zip");
    const QString mismatch = snapshots + QStringLiteral("/instB-before-restore-2026-12-10-100000.zip");
    const QString unreadable = snapshots + QStringLiteral("/instB-2026-12-11-100000.zip");
    const QString stranger = snapshots + QStringLiteral("/stranger-2026-12-12-100000.zip");
    const QString badStamp = snapshots + QStringLiteral("/instB-2026-13-45-999999.zip");
    const QString worldZip = cache + QStringLiteral("/backups/worlds/world-2026-12-13-100000.zip");
    for (const QString &path : {userA, safetyA, upgradeA, pendingA, orphanA, userB, safetyB,
                                safetyB2, unreadable, stranger, badStamp, worldZip}) {
        writeFileAt(path, QByteArray("not-a-real-zip"));
    }
    bool zipsOk = makeSnapshotZip(wrongKind, QStringLiteral("instB"), false,
                                  BackupFiles::Kind::World);
    zipsOk = makeSnapshotZip(wrongRoot, QStringLiteral("instB"), false,
                             BackupFiles::Kind::Instance, QStringLiteral("别的实例")) && zipsOk;
    zipsOk = makeSnapshotZip(mismatch, QStringLiteral("instB"), /*safety=*/false) && zipsOk;
    check(zipsOk, "备份清理：三份清单对不上的快照夹具建好");
    if (!zipsOk) return;

    writeUpgradeJournal(upgradesRoot, QStringLiteral("txn-committed"), QStringLiteral("instA"),
                        QStringLiteral("committed"), upgradeA);
    writeUpgradeJournal(upgradesRoot, QStringLiteral("txn-pending"), QStringLiteral("instA"),
                        QStringLiteral("prepared"), pendingA);
    // 游戏目录被搬过：记录里那条绝对路径早就不在了，同名的那一份跟着搬到了这里。
    writeUpgradeJournal(upgradesRoot, QStringLiteral("txn-rebased"), QStringLiteral("instB"),
                        QStringLiteral("committed"),
                        QStringLiteral("Z:/gone/versions/.wtfml/cache/backups/instances/"
                                       "instB-before-restore-2026-12-07-100000-2.zip"));

    const QString filesAProgram = makeFilesBackup(filesRoot, QStringLiteral("instA"),
                                                  QStringLiteral("repair.commit"),
                                                  QStringLiteral("s-old"), now.addDays(-30));
    const QString filesALive = makeFilesBackup(filesRoot, QStringLiteral("instA"),
                                               QStringLiteral("fs.write"), QStringLiteral("s-live"),
                                               now.addDays(-1));
    const QString filesBUser = makeFilesBackup(filesRoot, QStringLiteral("instB"),
                                               QStringLiteral("backup.create"),
                                               QStringLiteral("s-old"), now.addDays(-30));
    const QString filesBGone = makeFilesBackup(filesRoot, QStringLiteral("instB"),
                                               QStringLiteral("fs.write"), QStringLiteral("s-old"),
                                               now.addDays(-30));
    // 夹具没坏：把最后一份的实例 id 改成盘上不存在的，钉「认不出」那一条。
    {
        bool ok = false;
        const BackupFiles::Manifest manifest =
            BackupFiles::readManifest(filesBGone, &ok, nullptr);
        BackupFiles::Manifest edited = manifest;
        edited.sourceInstanceId = QStringLiteral("已删除的实例");
        writeFileAt(filesBGone + QStringLiteral("/") + BackupFiles::manifestEntryName(),
                    BackupFiles::manifestToJson(edited));
    }
    const QString pendingDir = filesRoot + QStringLiteral("/") +
                               QUuid::createUuid().toString(QUuid::WithoutBraces) +
                               QStringLiteral(".pending-") +
                               QUuid::createUuid().toString(QUuid::WithoutBraces);
    writeFileAt(pendingDir + QStringLiteral("/") + BackupFiles::manifestEntryName(),
                QByteArray("{}"));
    const QString notAnId = filesRoot + QStringLiteral("/随手放的一份");
    writeFileAt(notAnId + QStringLiteral("/") + BackupFiles::manifestEntryName(),
                QByteArray("{}"));
    const QString noManifest = filesRoot + QLatin1Char('/') +
                               QUuid::createUuid().toString(QUuid::WithoutBraces);
    writeFileAt(noManifest + QStringLiteral("/files/config/a.txt"), QByteArray("data"));

    Options options;
    options.workspaceRecordsRoot = recordsRoot;
    options.transactionRoot = transactionRoot;
    options.programBackupRetentionDays = 0;  // 夹具刚建出来就算旧，省掉改文件时间
    options.filesExemptNewest = 0;            // 这一段要的就是「过保留期就进自动档」
    const QList<Item> items = LauncherCacheJanitor::scan(gameDir, options);
    check(!items.isEmpty(), "备份清理：扫出条目");

    const auto at = [&items](const QString &path) { return itemFor(items, path); };
    const auto categoryIs = [](const Item *item, Category category) {
        return item != nullptr && item->category == category;
    };

    // 程序自建标记 + 保留期：用户点的与程序做的分开算。
    const auto *userAItem = at(userA);
    const auto *safetyAItem = at(safetyA);
    const auto *orphanAItem = at(orphanA);
    check(categoryIs(userAItem, Category::InstanceSnapshot) && userAItem->reclaimable &&
              !userAItem->programCreated && !userAItem->autoClean &&
              userAItem->instanceId == QStringLiteral("instA") && userAItem->bytes > 0,
          "备份清理：用户点的快照可回收但自动档不删");
    check(categoryIs(safetyAItem, Category::InstanceSnapshot) && safetyAItem->reclaimable &&
              safetyAItem->programCreated && safetyAItem->autoClean,
          "备份清理：还原前的安全快照是程序自建，过保留期进自动档");
    check(categoryIs(orphanAItem, Category::InstanceSnapshot) && orphanAItem->reclaimable &&
              orphanAItem->programCreated && orphanAItem->autoClean,
          "备份清理：事务目录已不存在的升级快照（issue 里那 8.5 GiB）可回收且进自动档");

    // 判据 4：事务记录引用 / 没结束的事务。
    check(blockedWithReason(at(upgradeA)), "备份清理：事务记录引用着的那份不动");
    check(blockedWithReason(at(pendingA)), "备份清理：没结束的事务自己打的快照不动");
    check(blockedWithReason(at(safetyB2)),
          "备份清理：记录里那条旧路径不在了，同名的那一份同样不动");
    check(at(safetyB) != nullptr && at(safetyB)->reclaimable,
          "备份清理：同一实例另一份没被引用的快照照旧可回收");

    // 判据 6：认不出的不动。
    check(blockedWithReason(at(stranger)), "备份清理：所属实例已不在的快照认不出，不动");
    check(blockedWithReason(at(badStamp)), "备份清理：时间戳解析不出的快照认不出，不动");
    check(at(worldZip) == nullptr, "备份清理：世界备份不归这一层管");

    // 判据 1：备份 / 还原任务在跑。
    {
        Options busy = options;
        busy.backupBusy = true;
        const QList<Item> busyItems = LauncherCacheJanitor::scan(gameDir, busy);
        bool allBlocked = true;
        for (const Item &item : busyItems) {
            if (item.category != Category::InstanceSnapshot && item.category != Category::AgentFilesBackup) continue;
            allBlocked = allBlocked && blockedWithReason(itemFor(busyItems, item.path));
        }
        check(allBlocked && itemFor(busyItems, userA) != nullptr,
              "备份清理：备份 / 还原任务在跑时两类备份一条都不动");
    }
    // 判据 2：实例正在运行 / 安装 / 复制 / 改名 / 删除。
    {
        Options running = options;
        running.busyInstanceIds = {QStringLiteral("instA")};
        const QList<Item> runningItems = LauncherCacheJanitor::scan(gameDir, running);
        check(blockedWithReason(itemFor(runningItems, userA)) &&
                  blockedWithReason(itemFor(runningItems, filesAProgram)) &&
                  itemFor(runningItems, userB) != nullptr && itemFor(runningItems, userB)->reclaimable,
              "备份清理：正在跑的实例的快照与 Files 备份不动，别的实例照旧");
    }
    // 判据 3：实例有活动修复事务。
    {
        AgentRepairTransactionStore transactions(transactionRoot);
        AgentRepairTransactionRecord record;
        record.id = AgentRepairTransactionStore::newId();
        record.instanceId = QStringLiteral("instB");
        record.workspaceId = QStringLiteral("ws-1");
        record.state = QStringLiteral("ready");
        record.baseline.insert(QStringLiteral("config/a.txt"), QStringLiteral("00"));
        QString problem;
        check(transactions.create(record, &problem), "备份清理：活动修复事务登记成功", problem);
        const QList<Item> repairItems = LauncherCacheJanitor::scan(gameDir, options);
        check(blockedWithReason(itemFor(repairItems, userB)) &&
                  blockedWithReason(itemFor(repairItems, filesBUser)),
              "备份清理：有活动修复事务的实例两类备份都不动");
        record.state = QStringLiteral("committed");
        check(transactions.save(record, &problem), "备份清理：修复事务收尾", problem);
        const QList<Item> afterRepair = LauncherCacheJanitor::scan(gameDir, options);
        check(itemFor(afterRepair, userB) != nullptr && itemFor(afterRepair, userB)->reclaimable,
              "备份清理：修复事务结束后照旧可回收");
    }
    // 判据 5：活动智能体会话的 Files 备份。
    {
        Options live = options;
        live.protectedSessionId = QStringLiteral("s-live");
        const QList<Item> liveItems = LauncherCacheJanitor::scan(gameDir, live);
        check(blockedWithReason(itemFor(liveItems, filesALive)) &&
                  itemFor(liveItems, filesAProgram) != nullptr &&
                  itemFor(liveItems, filesAProgram)->reclaimable,
              "备份清理：活动会话的 Files 备份不动，别的会话照旧");
    }
    // Files 备份：标记、认不出、`.pending-`。
    const auto *programItem = at(filesAProgram);
    const auto *userItem = at(filesBUser);
    check(categoryIs(programItem, Category::AgentFilesBackup) && programItem->reclaimable &&
              programItem->programCreated && programItem->autoClean && programItem->bytes > 0 &&
              programItem->instanceId == QStringLiteral("instA"),
          "备份清理：修复提交前的那份 Files 备份是程序自建，过保留期进自动档");
    check(categoryIs(userItem, Category::AgentFilesBackup) && userItem->reclaimable &&
              !userItem->programCreated && !userItem->autoClean,
          "备份清理：`backup.create` 那份是用户让备的，自动档不删");
    check(blockedWithReason(at(filesBGone)), "备份清理：所属实例已不在的 Files 备份认不出，不动");
    check(blockedWithReason(at(notAnId)), "备份清理：目录名不是备份 id 的不动");
    check(blockedWithReason(at(noManifest)), "备份清理：无法读取清单的 Files 备份不动");
    check(at(pendingDir) == nullptr, "备份清理：`.pending-` 暂存目录不列也不碰");
    // 保留份数：每个实例最新 `filesExemptNewest` 份不自动删（这里 instA 两份都旧）。
    {
        Options keep = options;
        keep.filesExemptNewest = 1;
        const QList<Item> keepItems = LauncherCacheJanitor::scan(gameDir, keep);
        const auto *newest = itemFor(keepItems, filesALive);
        const auto *older = itemFor(keepItems, filesAProgram);
        check(newest != nullptr && older != nullptr && !newest->autoClean && older->autoClean &&
                  newest->lastTouched > older->lastTouched,
              "备份清理：每个实例最新一份 Files 备份不进自动档，更旧的那份进");
    }
    // 设置关掉：程序自建的也不进自动档。
    {
        Options off = options;
        off.autoCleanProgramBackups = false;
        const QList<Item> offItems = LauncherCacheJanitor::scan(gameDir, off);
        bool anyAuto = false;
        for (const Item &item : offItems) {
            if (item.category == Category::InstanceSnapshot || item.category == Category::AgentFilesBackup) {
                anyAuto = anyAuto || item.autoClean;
            }
        }
        check(!anyAuto, "备份清理：设置关着时两类备份一条都不进自动档");
    }

    // 判据 6 / 8：清单校验在删之前 —— 名字对、清单不对的三份删不掉，盘上一个字节不动。
    {
        QList<Item> request;
        for (const QString &path : {wrongKind, wrongRoot, mismatch, unreadable}) {
            const auto *item = at(path);
            if (item != nullptr) request.append(*item);
        }
        check(request.size() == 4, "备份清理：四份清单对不上的快照都列在可回收里（只按名字认）");
        const LauncherCacheJanitor::CleanResult result =
            LauncherCacheJanitor::clean(gameDir, request, options);
        check(result.removed.isEmpty() && result.failed.size() == 4 &&
                  QFileInfo::exists(wrongKind) && QFileInfo::exists(wrongRoot) &&
                  QFileInfo::exists(mismatch) && QFileInfo::exists(unreadable),
              "备份清理：不是实例快照 / 目录名对不上 / 记号对不上 / 无法读取清单的，删之前被拦下",
              result.failed.join(QLatin1Char('|')));
    }

    // ---------- 第二段：真删 ----------
    const QString gameDir2 = temp.filePath(QStringLiteral("game2"));
    const QString cache2 = AppPaths::launcherCacheDirFor(gameDir2);
    const QString snapshots2 = cache2 + QStringLiteral("/backups/instances");
    const QString filesRoot2 = cache2 + QStringLiteral("/backups/files");
    writeFileAt(gameDir2 + QStringLiteral("/versions/instC/marker.txt"), QByteArray("c"));
    const QString userC = snapshots2 + QStringLiteral("/instC-2026-12-01-100000.zip");
    const QString safetyC = snapshots2 + QStringLiteral("/instC-before-restore-2026-12-02-100000.zip");
    const QString orphanC =
        snapshots2 + QStringLiteral("/instC-before-restore-2026-12-03-100000-txn-gone.zip");
    const QString journalC =
        snapshots2 + QStringLiteral("/instC-before-restore-2026-12-04-100000-txn-keep.zip");
    const QString worldC = cache2 + QStringLiteral("/backups/worlds/world-2026-12-05-100000.zip");
    writeFileAt(journalC, QByteArray("not-a-real-zip"));
    writeFileAt(worldC, QByteArray("not-a-real-zip"));
    bool zips2 = makeSnapshotZip(userC, QStringLiteral("instC"), /*safety=*/false);
    zips2 = makeSnapshotZip(safetyC, QStringLiteral("instC"), /*safety=*/true) && zips2;
    zips2 = makeSnapshotZip(orphanC, QStringLiteral("instC"), /*safety=*/true) && zips2;
    check(zips2, "备份清理：第二段三份真快照建好");
    if (!zips2) return;
    writeUpgradeJournal(cache2 + QStringLiteral("/instance-upgrades"),
                        QStringLiteral("txn-keep"), QStringLiteral("instC"),
                        QStringLiteral("committed"), journalC);
    const QString filesCProgram = makeFilesBackup(filesRoot2, QStringLiteral("instC"),
                                                  QStringLiteral("resources.install"),
                                                  QStringLiteral("s-old"), now.addDays(-30));
    const QString filesCUser = makeFilesBackup(filesRoot2, QStringLiteral("instC"),
                                               QStringLiteral("backup.create"),
                                               QStringLiteral("s-old"), now.addDays(-30));

    Options aged = options;
    aged.filesExemptNewest = 0;
    // 自动档：只删程序自建的三份；用户点的、被事务引用的、世界备份一个字节不动。
    {
        const QList<Item> before = LauncherCacheJanitor::scan(gameDir2, aged);
        check(itemFor(before, userC) != nullptr && !itemFor(before, userC)->autoClean &&
                  itemFor(before, safetyC) != nullptr && itemFor(before, safetyC)->autoClean &&
                  itemFor(before, orphanC) != nullptr && itemFor(before, orphanC)->autoClean &&
                  blockedWithReason(itemFor(before, journalC)) &&
                  itemFor(before, filesCProgram) != nullptr && itemFor(before, filesCProgram)->autoClean &&
                  itemFor(before, filesCUser) != nullptr && !itemFor(before, filesCUser)->autoClean,
              "备份清理：第二段扫描逐份对上（自动档三份，其余不动）");
        const LauncherCacheJanitor::CleanResult result =
            LauncherCacheJanitor::autoClean(gameDir2, aged);
        check(result.failed.isEmpty() && result.removed.size() == 3,
              "备份清理：自动档只删程序自建的那三份", QString::number(result.removed.size()));
        check(!QFileInfo::exists(safetyC) && !QFileInfo::exists(orphanC) &&
                  !QFileInfo::exists(filesCProgram),
              "备份清理：程序自建的快照与 Files 备份目录已删");
        check(QFileInfo::exists(userC) && QFileInfo::exists(filesCUser) &&
                  QFileInfo::exists(journalC) && QFileInfo::exists(worldC),
              "备份清理：用户点的、被事务引用的、世界备份一个字节没动");
    }
    // 只删点名的：清单外的路径一个字节都不动。
    {
        LauncherCacheJanitor::Item stray;
        stray.category = Category::InstanceSnapshot;
        stray.path = temp.filePath(QStringLiteral("stray.zip"));
        writeFileAt(stray.path, QByteArray("stray"));
        const LauncherCacheJanitor::CleanResult strayResult =
            LauncherCacheJanitor::clean(gameDir2, {stray}, aged);
        check(strayResult.removed.isEmpty() && strayResult.failed.isEmpty() &&
                  QFileInfo::exists(stray.path),
              "备份清理：清单外的快照路径不删");
        const QList<Item> now2 = LauncherCacheJanitor::scan(gameDir2, aged);
        const auto *userItem2 = itemFor(now2, userC);
        const auto *filesUser2 = itemFor(now2, filesCUser);
        check(userItem2 != nullptr && filesUser2 != nullptr, "备份清理：手动那两份仍在清单里");
        if (userItem2 != nullptr && filesUser2 != nullptr) {
            const LauncherCacheJanitor::CleanResult one =
                LauncherCacheJanitor::clean(gameDir2, {*userItem2}, aged);
            check(one.removed.size() == 1 && one.failed.isEmpty() && one.freedBytes > 0 &&
                      !QFileInfo::exists(userC) && QFileInfo::exists(filesCUser) &&
                      QFileInfo::exists(journalC),
                  "备份清理：手动点名一份快照，只删那一份并算出释放量");
            const QList<Item> now3 = LauncherCacheJanitor::scan(gameDir2, aged);
            const auto *filesUser3 = itemFor(now3, filesCUser);
            check(filesUser3 != nullptr, "备份清理：Files 备份仍在清单里");
            if (filesUser3 != nullptr) {
                const LauncherCacheJanitor::CleanResult two =
                    LauncherCacheJanitor::clean(gameDir2, {*filesUser3}, aged);
                check(two.removed.size() == 1 && two.failed.isEmpty() && two.freedBytes > 0 &&
                          !QFileInfo::exists(filesCUser),
                      "备份清理：手动点名一份 Files 备份，整只目录删掉");
            }
        }
    }
    // ---------- 手动那一趟按类别分堆（`planForPrompt`）----------
    {
        QList<Item> mixed;
        const auto add = [&mixed](Category category, bool reclaimable, const QString &id) {
            Item item;
            item.category = category;
            item.id = id;
            item.path = QStringLiteral("/x/") + id;
            item.reclaimable = reclaimable;
            if (!reclaimable) item.reason = QStringLiteral("原因");
            mixed.append(item);
        };
        add(Category::AgentWorkspace, true, QStringLiteral("ws"));
        add(Category::StaleStaging, true, QStringLiteral("staging"));
        add(Category::OldReport, true, QStringLiteral("report"));
        add(Category::InstanceSnapshot, true, QStringLiteral("snapshot"));
        add(Category::AgentFilesBackup, true, QStringLiteral("files"));
        add(Category::UpgradeRollback, true, QStringLiteral("rollback"));
        add(Category::InstanceSnapshot, false, QStringLiteral("snapshot-blocked"));
        add(Category::AgentFilesBackup, false, QStringLiteral("files-blocked"));
        add(Category::OldReport, false, QStringLiteral("report-blocked"));
        const LauncherCacheJanitor::PromptPlan plan = LauncherCacheJanitor::planForPrompt(mixed);
        check(plan.safe.size() == 3 && plan.snapshots.size() == 1 && plan.filesBackups.size() == 1 &&
                  plan.rollback.size() == 1 && plan.skipped.size() == 2,
              "备份清理：分堆 —— 工作区 / 暂存 / 报告一堆，快照一堆，Files 备份一堆，回滚数据一堆");
        check(plan.snapshots.constFirst().id == QStringLiteral("snapshot") &&
                  plan.filesBackups.constFirst().id == QStringLiteral("files") &&
                  plan.skipped.at(0).id == QStringLiteral("snapshot-blocked") &&
                  plan.skipped.at(1).id == QStringLiteral("files-blocked"),
              "备份清理：两类备份里没被认出的那几份单独进「未清理」，别的类别的不进");
        const LauncherCacheJanitor::PromptPlan empty =
            LauncherCacheJanitor::planForPrompt({});
        check(empty.safe.isEmpty() && empty.snapshots.isEmpty() && empty.filesBackups.isEmpty() &&
                  empty.rollback.isEmpty() && empty.skipped.isEmpty(),
              "备份清理：空清单分出四个空堆");
    }
    check(!LauncherCacheJanitor::categoryLabel(Category::InstanceSnapshot).isEmpty() &&
              !LauncherCacheJanitor::categoryLabel(Category::AgentFilesBackup).isEmpty(),
          "备份清理：两个新类别都有名字");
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

    // 原地升级的回滚数据（已提交）与一份没走到头的事务。
    const QString rollbackInstance = QStringLiteral("rollback-instance");
    const QString committedTxn = QStringLiteral("upgrade-tx-1");
    const QString committedDir = upgradesRoot + QLatin1Char('/') + committedTxn;
    writeFileAt(committedDir + QStringLiteral("/journal.json"),
                QJsonDocument(QJsonObject{{QStringLiteral("transactionId"), committedTxn},
                                         {QStringLiteral("instanceId"), rollbackInstance},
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
    check(oldItem && oldItem->instanceId == QStringLiteral("1.20.1-forge"),
          "缓存清理：工作区明细显示来源实例，不按测试副本目录名猜测");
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
          "缓存清理：已提交事务的回滚数据列出来");
    check(committedOriginal != nullptr && !committedOriginal->autoClean,
          "缓存清理：回滚数据自动档不删");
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
          "缓存清理：回滚数据与未收尾事务都不碰");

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

    if (committedOriginal) {
        auto busy = options;
        busy.busyInstanceIds.insert(rollbackInstance);
        check(LauncherCacheJanitor::clean(gameDir, {*committedOriginal}, busy).removed.isEmpty() &&
                  QFileInfo::exists(committedOriginal->path),
              "盘点后实例开始运行，保留回滚数据");
        auto wrong = *committedOriginal;
        wrong.category = LauncherCacheJanitor::Category::StaleStaging;
        check(LauncherCacheJanitor::clean(gameDir, {wrong}, options).removed.isEmpty() &&
                  QFileInfo::exists(committedOriginal->path),
              "路径相同但确认类别不同，不能通过普通清理删除回滚数据");
    }
    if (freshItem) {
        const QString added = freshRoot + QStringLiteral("/new/after-scan.txt");
        writeFileAt(added, QByteArrayLiteral("new"));
        check(LauncherCacheJanitor::clean(gameDir, {*freshItem}, options).removed.isEmpty() &&
                  QFileInfo::exists(added),
              "盘点后新增的工作区文件不会随旧清单一起被清理");
    }
#ifdef Q_OS_LINUX
    {
        const QString linkedGame = temp.filePath(QStringLiteral("linked-game"));
        const QString external = temp.filePath(QStringLiteral("external"));
        const QString linkedCache = AppPaths::launcherCacheDirFor(linkedGame);
        writeFileAt(external + QStringLiteral("/operation-reports/keep.json"), QByteArrayLiteral("{}"));
        auto all = options;
        all.reportKeepCount = 0;
        check(QDir().mkpath(QFileInfo(linkedCache).absolutePath()) && QFile::link(external, linkedCache) &&
                  LauncherCacheJanitor::scan(linkedGame, all).isEmpty(),
              "缓存根为链接时不穿过父目录盘点其它目录");
    }
#endif

    // 回滚数据由用户点名才删。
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
          "缓存清理：点名的回滚数据删掉并算出释放量");
    check(!QFileInfo::exists(committedDir + QStringLiteral("/original")) &&
              !QFileInfo::exists(committedDir + QStringLiteral("/replaced")),
          "缓存清理：回滚数据已删");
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

    runBackupCacheJanitorTests();
}
