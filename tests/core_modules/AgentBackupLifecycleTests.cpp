/**
 * @file AgentBackupLifecycleTests.cpp
 * @brief 维护备份元数据、owner/source/sourceSessionId、来源 Session 删除后仍可读。
 */

#include "Support.hpp"

#include "agent/AgentBackupIndex.hpp"
#include "agent/AgentSessionStore.hpp"
#include "util/AppPaths.hpp"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

void runAgentBackupLifecycleTests() {
    QTemporaryDir fixture;
    AgentBackupIndex backups(fixture.path() + QStringLiteral("/backups"));
    QString backupId;
    QString problem;
    const QByteArray original("maxMemory = 4096\n");
    check(backups.createFromBytes(QStringLiteral("session-1"), QStringLiteral("inst-1"),
                                  QStringLiteral("config/a.toml"), original,
                                  QStringLiteral("fs.write 前备份"), &backupId, &problem),
          "备份：创建", problem);
    check(!backupId.isEmpty(), "备份：生成 id");
    QList<AgentBackupEntry> entries;
    check(backups.list(&entries, &problem) && entries.size() == 1, "备份：列表");
    const AgentBackupEntry entry = entries.constFirst();
    check(entry.owner == QStringLiteral("agent") &&
              entry.source == QStringLiteral("agent-session") &&
              entry.storage == QStringLiteral("agent-maintenance"),
          "备份：owner/source/storage 正确");
    check(entry.sourceSessionId == QStringLiteral("session-1"),
          "备份：保留来源会话 id");
    check(entry.instanceId == QStringLiteral("inst-1"), "备份：保留实例 id");
    check(entry.sha256.size() == 64 && entry.size == original.size(),
          "备份：记录 sha256/大小");
    check(entry.originalPaths.contains(QStringLiteral("config/a.toml")),
          "备份：记录来源相对路径");
    QByteArray restored;
    check(backups.readOriginal(backupId, &restored, &problem) && restored == original,
          "备份：内容可解出", problem);

    // 元数据明文不含内容。
    QFile meta(backups.dirFor(backupId) + QStringLiteral("/meta.json"));
    check(meta.open(QIODevice::ReadOnly), "备份：读元数据");
    const QByteArray metaBytes = meta.readAll();
    check(!metaBytes.contains("maxMemory = 4096"), "备份：元数据不含文件内容");
    const QJsonObject metaObject = QJsonDocument::fromJson(metaBytes).object();
    meta.close();
    check(!metaObject.value(QStringLiteral("approved")).toBool(false),
          "备份：元数据不存审批结果");

    // 删除来源会话不删备份。
    AgentSessionStore sessions(fixture.path());
    AgentSession session;
    sessions.create(&session, &problem);
    check(sessions.requestDeletion(session.meta.id, &problem) &&
              sessions.completeDeletion(session.meta.id, &problem, nullptr),
          "备份：来源会话可删除");
    check(QFileInfo::exists(backups.dirFor(backupId) + QStringLiteral("/meta.json")),
          "备份：删除会话后备份仍在");
    entries.clear();
    backups.list(&entries, nullptr);
    check(!entries.isEmpty() && entries.constFirst().sourceSessionId == QStringLiteral("session-1"),
          "备份：来源会话删除后元数据仍可读");

    // 只允许清理 owner=agent。
    check(backups.removeOwnedBackup(backupId, &problem), "备份：清理 owner=agent 成功", problem);
    check(!QFileInfo::exists(backups.dirFor(backupId)), "备份：清理后目录消失");

    // 伪造 owner=user 的元数据，清理必须拒绝。
    const QString foreignId = QStringLiteral("foreign-1");
    QDir().mkpath(backups.dirFor(foreignId));
    QJsonObject foreign{{QStringLiteral("schema"), 1},
                        {QStringLiteral("backupId"), foreignId},
                        {QStringLiteral("owner"), QStringLiteral("user")},
                        {QStringLiteral("source"), QStringLiteral("user-export")}};
    QFile foreignMeta(backups.dirFor(foreignId) + QStringLiteral("/meta.json"));
    check(foreignMeta.open(QIODevice::WriteOnly), "备份：写一份外部来源的元数据", foreignMeta.fileName());
    foreignMeta.write(QJsonDocument(foreign).toJson());
    foreignMeta.close();
    check(!backups.removeOwnedBackup(foreignId, &problem), "备份：owner=user 不允许 Agent 清理");
    check(QFileInfo::exists(backups.dirFor(foreignId) + QStringLiteral("/meta.json")),
          "备份：共享/外部备份未被误删");

    // ---------- 多文件备份（Stage 2 的 backup.create）----------
    QList<QPair<QString, QByteArray>> files{
        {QStringLiteral("config/a.toml"), QByteArray("maxMemory = 4096\n")},
        {QStringLiteral("mods/sodium.jar"), QByteArray::fromHex("504b0304")},
        {QStringLiteral("servers.dat"), QByteArray::fromHex("0a0d0a00")}};
    QString multiId;
    check(backups.createFromFiles(QStringLiteral("session-1"), QStringLiteral("1.20.1"),
                                  files, QStringLiteral("backup.create：config+mods"), &multiId,
                                  &problem),
          "备份：多文件备份写入成功", problem);
    QList<AgentBackupEntry> multiEntries;
    backups.list(&multiEntries, nullptr);
    bool foundMulti = false;
    for (const AgentBackupEntry &entry : multiEntries) {
        if (entry.backupId != multiId) continue;
        foundMulti = entry.originalPaths.size() == 3 && entry.owner == QStringLiteral("agent");
    }
    check(foundMulti, "备份：多文件备份的元数据记下三条相对路径");
    QList<QPair<QString, QByteArray>> restoredFiles;
    check(backups.readFiles(multiId, &restoredFiles, &problem), "备份：多文件备份可读回", problem);
    check(restoredFiles.size() == 3, "备份：读回三个文件", QString::number(restoredFiles.size()));
    check(restoredFiles.constFirst().second == QByteArray("maxMemory = 4096\n"),
          "备份：文本内容逐字节一致");
    check(restoredFiles.at(1).second == QByteArray::fromHex("504b0304"),
          "备份：二进制内容逐字节一致");

    // 单文件备份（createFromBytes）也要能被 readFiles 读回（前面那份已经被清理过）。
    QString singleId;
    check(backups.createFromBytes(QStringLiteral("session-1"), QStringLiteral("1.20.1"),
                                  QStringLiteral("options.txt"), QByteArray("fov:0.0\n"),
                                  QStringLiteral("单元测试"), &singleId, &problem),
          "备份：单文件备份写入成功", problem);
    QList<QPair<QString, QByteArray>> single;
    check(backups.readFiles(singleId, &single, &problem), "备份：单文件备份也能走 readFiles",
          problem);
    check(single.size() == 1, "备份：单文件备份读回一条");

    // ---------- #129：旧库冻结，但照旧列得出、还原得了 ----------
    // 新备份落在当前游戏文件夹（cache/backups/files）；旧库里的条目按原 id 一起列出。
    const QString originalGameDir = AppPaths::minecraftDir();
    AppPaths::setMinecraftDir(fixture.path() + QStringLiteral("/game"));
    QString writeId;
    check(backups.createFromBytes(QStringLiteral("session-9"), QStringLiteral("1.20.1"),
                                  QStringLiteral("options.txt"), QByteArray("fov:70\n"),
                                  QStringLiteral("写入文件前的备份"), &writeId, &problem),  // i18n-ignore
          "备份：旧库写入一份 fs.write 备份", problem);
    const QList<AgentBackups::Item> legacyItems = AgentBackups::list(QStringLiteral("1.20.1"), &backups);
    const auto itemOf = [&legacyItems](const QString &id) {
        for (const AgentBackups::Item &item : legacyItems) {
            if (item.backupId == id) return item;
        }
        return AgentBackups::Item();
    };
    check(itemOf(writeId).legacy() && itemOf(writeId).trigger == AgentBackups::kTriggerWrite &&
              itemOf(writeId).sessionId == QStringLiteral("session-9") &&
              itemOf(multiId).trigger == AgentBackups::kTriggerCreate &&
              itemOf(multiId).scope == QStringLiteral("config+mods"),
          "备份：旧库条目按原 id 列出，按 reason 认出来源");
    check(AgentBackups::list(QStringLiteral("other-instance"), &backups).isEmpty(),
          "备份：旧库条目只出现在自己的实例下");
    const QString instanceDir = fixture.path() + QStringLiteral("/game/versions/1.20.1");
    QDir().mkpath(instanceDir);
    QFile current(instanceDir + QStringLiteral("/options.txt"));
    check(current.open(QIODevice::WriteOnly), "备份：造当前的 options.txt", current.fileName());
    current.write("fov:110\n");
    current.close();
    QList<BackupFiles::FilePayload> legacyFiles;
    check(AgentBackups::readFiles(itemOf(writeId), &backups, &legacyFiles, &problem) &&
              legacyFiles.size() == 1,
          "备份：旧库条目照旧解密读回", problem);
    BackupFiles::Manifest safety;
    safety.root = QStringLiteral("files");
    safety.label = QStringLiteral("1.20.1");
    safety.sourceInstanceId = QStringLiteral("1.20.1");
    const BackupFiles::RestoreResult restoredLegacy =
        BackupFiles::restoreFiles(instanceDir, legacyFiles, safety);
    QFile after(instanceDir + QStringLiteral("/options.txt"));
    const bool legacyReopened = after.open(QIODevice::ReadOnly);
    check(restoredLegacy.ok && legacyReopened && after.readAll() == QByteArray("fov:70\n"),
          "备份：旧库条目还原成功", restoredLegacy.problem);
    after.close();
    const QList<AgentBackups::Item> afterRestore = AgentBackups::list(QStringLiteral("1.20.1"), &backups);
    // 新格式时间只到秒，和同一秒写的旧条目谁先谁后不定：按内容找，不按位置。
    check(std::any_of(afterRestore.cbegin(), afterRestore.cend(),
                      [](const AgentBackups::Item &item) {
                          return !item.legacy() &&
                                 item.trigger == AgentBackups::kTriggerBeforeRestore;
                      }),
          "备份：还原前快照写进新格式，旧库不再增加");
    QList<AgentBackupEntry> frozen;
    backups.list(&frozen, nullptr);
    check(std::none_of(frozen.cbegin(), frozen.cend(), [](const AgentBackupEntry &entry) {
              return entry.reason.contains(QStringLiteral("恢复"));  // i18n-ignore
          }),
          "备份：旧库没有新写入");

    // ---------- C2-3：修复备份的启动设置写回（备份页与 backup.restore 共用这一处） ----------
    {
        const QJsonArray settings{
            QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                        {QStringLiteral("old"), 4096}, {QStringLiteral("new"), 8192}},
            QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.xms")},
                        {QStringLiteral("old"), 1024}, {QStringLiteral("new"), 2048}}};
        QJsonObject current{{QStringLiteral("memory.xmx"), 8192},
                            {QStringLiteral("memory.xms"), 6144}};
        QStringList applied;
        QStringList skipped;
        const QString problem = AgentBackups::restoreManifestSettings(
            settings,
            [&current](const QString &key) { return current.value(key); },
            [&current, &applied](const QString &key, const QJsonValue &value, QString *) {
                applied.append(key);
                current.insert(key, value);
                return true;
            },
            &skipped);
        check(problem.isEmpty() && current.value(QStringLiteral("memory.xmx")).toInt() == 4096 &&
                  current.value(QStringLiteral("memory.xms")).toInt() == 6144 &&
                  applied == QStringList{QStringLiteral("memory.xmx")} &&
                  skipped == QStringList{QStringLiteral("memory.xms")},
              "★ 修复备份还原：只改「现值 == 修复写入的 new」的设置，玩家改过的不动",
              skipped.join(QLatin1Char(',')));
        // 写回失败要如实报出来，不能假装成功。
        QJsonObject fresh{{QStringLiteral("memory.xmx"), 8192}};
        const QString failed = AgentBackups::restoreManifestSettings(
            QJsonArray{settings.at(0)},
            [&fresh](const QString &key) { return fresh.value(key); },
            [](const QString &, const QJsonValue &, QString *problem) {
                if (problem != nullptr) *problem = QStringLiteral("写不进去");  // i18n-ignore
                return false;
            },
            &skipped);
        check(failed == QStringLiteral("写不进去"), "修复备份还原：设置写回失败如实返回", failed);
    }

    // ---------- D2-1：新增文件记 sha1（安装备份与修复/写入备份同一规则） ----------
    {
        const QString instanceId = QStringLiteral("d21-lifecycle");
        const QString sha1 = QString::fromLatin1(
            QCryptographicHash::hash(QByteArray("JEI"), QCryptographicHash::Sha1).toHex());
        const QHash<QString, QString> addedHashes{{QStringLiteral("mods/jei.jar"), sha1}};
        QString backupId;
        QString backupDir;
        QString problem;
        check(AgentBackups::write(QString(AgentBackups::kTriggerResourceInstall),
                                  instanceId, QStringLiteral("session-d21"),
                                  QStringLiteral("装模组"), QString(), {}, &backupId, &backupDir,
                                  &problem, {QStringLiteral("mods/jei.jar")}, {}, QString(),
                                  addedHashes, QStringLiteral("JEI")),
              "★ D2-1 安装备份写得出来（files 空、只有 added）", problem);
        AgentBackups::Item item;
        for (const AgentBackups::Item &candidate : AgentBackups::list(instanceId, &backups)) {
            if (candidate.backupId == backupId) item = candidate;
        }
        check(item.trigger == QString(AgentBackups::kTriggerResourceInstall) &&
                  item.addedHashes == addedHashes && item.title == QStringLiteral("JEI") &&
                  item.added == QStringList{QStringLiteral("mods/jei.jar")},
              "★ D2-1 列出来的那份备份带着 addedHashes 和资源名");
        const QString instanceDir = AppPaths::versionDir(instanceId);
        QDir().mkpath(instanceDir + QStringLiteral("/mods"));
        QFile current(instanceDir + QStringLiteral("/mods/jei.jar"));
        check(current.open(QIODevice::WriteOnly), "D2-1 造装完之后又被改过的文件", current.fileName());
        current.write("JEI+PLAYER");
        current.close();
        BackupFiles::Manifest safety;
        safety.root = QStringLiteral("files");
        safety.label = instanceId;
        safety.sourceInstanceId = instanceId;
        const BackupFiles::RestoreResult kept = BackupFiles::restoreFiles(
            instanceDir, {}, safety, item.added, item.addedHashes);
        check(kept.ok && kept.keptModified == QStringList{QStringLiteral("mods/jei.jar")} &&
                  QFileInfo(instanceDir + QStringLiteral("/mods/jei.jar")).isFile(),
              "★★ D2-1 装完改过的文件撤销时保留", kept.problem);
        QFile reset(instanceDir + QStringLiteral("/mods/jei.jar"));
        check(reset.open(QIODevice::WriteOnly | QIODevice::Truncate), "D2-1 把文件改回安装时的内容");
        reset.write("JEI");
        reset.close();
        const BackupFiles::RestoreResult removed = BackupFiles::restoreFiles(
            instanceDir, {}, safety, item.added, item.addedHashes);
        check(removed.ok && !QFileInfo::exists(instanceDir + QStringLiteral("/mods/jei.jar")),
              "★★ D2-1 内容没变就删掉", removed.problem);
    }

    // ---------- D2-1b：同一会话先新建、后改写的文件，整组还原只删不往回写 ----------
    {
        const QString path = QStringLiteral("config/x.toml");
        const QString sha1 = QString::fromLatin1(
            QCryptographicHash::hash(QByteArray("first\n"), QCryptographicHash::Sha1).toHex());
        // 计划是纯函数：手搓两组 item，先按「从新到旧」把三条规则钉一遍。
        AgentBackups::Item created;  // 第一份：新建（files 空、added 带 hash）
        created.backupId = QStringLiteral("d21b-first");
        created.trigger = QString(AgentBackups::kTriggerWrite);
        created.sessionId = QStringLiteral("s-d21b");
        created.added = QStringList{path};
        created.addedHashes = {{path, sha1}};
        AgentBackups::Item rewrote;  // 第二份：改写（paths）
        rewrote.backupId = QStringLiteral("d21b-second");
        rewrote.trigger = QString(AgentBackups::kTriggerWrite);
        rewrote.sessionId = QStringLiteral("s-d21b");
        rewrote.paths = QStringList{path};
        const QList<AgentBackups::Item> group{rewrote, created};

        const AgentBackups::RestorePlan plan = AgentBackups::restorePlan(group);
        check(plan.files.isEmpty() && plan.removePaths == QStringList{path} &&
                  plan.removeHashes.isEmpty(),
              "★★ D2-1b 先建后改：计划里只删不放回，也不带 hash");
        check(plan.files.size() + plan.removePaths.size() == 1,
              "★ D2-1b 先建后改：备份页这一行只算 1 个文件",
              QString::number(plan.files.size() + plan.removePaths.size()));
        const AgentBackups::RestorePlan onlyCreated = AgentBackups::restorePlan({created});
        check(onlyCreated.files.isEmpty() && onlyCreated.removePaths == QStringList{path} &&
                  onlyCreated.removeHashes.value(path) == sha1,
              "★★ D2-1b 只建没改：照 D2-1 带新增时的 sha1");
        AgentBackups::Item older = rewrote;
        older.backupId = QStringLiteral("d21b-older");
        const AgentBackups::RestorePlan twice = AgentBackups::restorePlan({rewrote, older});
        check(twice.removePaths.isEmpty() && twice.files.size() == 1 &&
                  twice.files.constFirst().item == 1,
              "★ D2-1b 先改后改：放回最早那一份");

        // 整组还原：真造三份备份（新建 → 改写 → 再改写），盘上的文件是最后写进去的那份。
        AppPaths::setMinecraftDir(fixture.path() + QStringLiteral("/game-d21b"));
        const QString instanceId = QStringLiteral("1.20.1-d21b");
        const QString instanceDir = AppPaths::versionDir(instanceId);
        QDir().mkpath(instanceDir + QStringLiteral("/config"));
        const auto putFile = [&instanceDir, &path](const QByteArray &bytes) {
            QFile file(instanceDir + QLatin1Char('/') + path);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
            return file.write(bytes) == bytes.size();
        };
        const auto writeBackup = [&](const QList<BackupFiles::FilePayload> &files,
                                     const QHash<QString, QString> &hashes) {
            QString id;
            QString problem;
            const QStringList added = files.isEmpty() ? QStringList{path} : QStringList{};
            if (!AgentBackups::write(QString(AgentBackups::kTriggerWrite), instanceId,
                                     QStringLiteral("s-d21b"), QStringLiteral("先建后改"),
                                     QString(), files, &id, nullptr, &problem, added, {},
                                     QString(), hashes)) {
                check(false, "D2-1b 备份写得出来", problem);
            }
            return id;
        };
        const QString firstId = writeBackup({}, {{path, sha1}});
        check(putFile("first\n"), "D2-1b 造出第一份写入后的文件");
        const QString secondId = writeBackup({{path, QByteArray("first\n")}}, {});
        check(putFile("second\n"), "D2-1b 盘上是后来写进去的内容");

        BackupFiles::Manifest safety;
        safety.root = QStringLiteral("files");
        safety.label = instanceId;
        safety.sourceInstanceId = instanceId;

        // 先建后改：整组还原成功，文件删掉，安全备份里拿得回；不撞 restoreFiles 的路径判重。
        QList<AgentBackups::Item> listed = AgentBackups::list(instanceId, &backups);
        const auto itemOf = [&listed](const QString &id) {
            for (const AgentBackups::Item &item : std::as_const(listed)) {
                if (item.backupId == id) return item;
            }
            return AgentBackups::Item();
        };
        const QList<AgentBackups::Item> realGroup{itemOf(secondId), itemOf(firstId)};
        const AgentBackups::RestorePlan realPlan = AgentBackups::restorePlan(realGroup);
        const BackupFiles::RestoreResult removed = BackupFiles::restoreFiles(
            instanceDir, {}, safety, realPlan.removePaths, realPlan.removeHashes);
        QList<BackupFiles::FilePayload> safetyFiles;
        QByteArray safetyContent;
        if (BackupFiles::readFilesPayload(removed.safetyZip, &safetyFiles, nullptr) &&
            safetyFiles.size() == 1) {
            QFile kept(safetyFiles.constFirst().sourcePath);
            if (kept.open(QIODevice::ReadOnly)) safetyContent = kept.readAll();
        }
        check(removed.ok && !QFileInfo::exists(instanceDir + QLatin1Char('/') + path) &&
                  safetyFiles.size() == 1 && safetyFiles.constFirst().path == path &&
                  safetyContent == QByteArray("second\n"),
              "★★ D2-1b 先建后改整组还原：成功、文件删掉、还原前那份安全备份里拿得回",
              removed.problem);

        // 先改后改：两份都在 paths，照旧把最早那份内容放回去。
        const QString thirdId = writeBackup({{path, QByteArray("second\n")}}, {});
        check(putFile("second\n"), "D2-1b 再造出要还原掉的那份");
        listed = AgentBackups::list(instanceId, &backups);
        const QList<AgentBackups::Item> rewriteGroup{itemOf(thirdId), itemOf(secondId)};
        const AgentBackups::RestorePlan rewritePlan = AgentBackups::restorePlan(rewriteGroup);
        QList<BackupFiles::FilePayload> rewriteFiles;
        for (const AgentBackups::RestorePlan::File &file : rewritePlan.files) {
            QList<BackupFiles::FilePayload> part;
            if (AgentBackups::readFiles(rewriteGroup.at(file.item), &backups, &part, nullptr)) {
                for (const BackupFiles::FilePayload &payload : std::as_const(part)) {
                    if (payload.path.compare(file.path, Qt::CaseInsensitive) == 0) {
                        rewriteFiles.append(payload);
                    }
                }
            }
        }
        const BackupFiles::RestoreResult back = BackupFiles::restoreFiles(
            instanceDir, rewriteFiles, safety, rewritePlan.removePaths, rewritePlan.removeHashes);
        QFile after(instanceDir + QLatin1Char('/') + path);
        const bool reopened = after.open(QIODevice::ReadOnly);
        check(back.ok && rewriteFiles.size() == 1 && reopened && after.readAll() == QByteArray("first\n"),
              "★ D2-1b 先改后改：放回最早那份内容（原行为不变）", back.problem);
        after.close();
    }


    AppPaths::setMinecraftDir(originalGameDir);
}
