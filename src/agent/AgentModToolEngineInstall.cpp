/**
 * @file AgentModToolEngineInstall.cpp
 * @brief `mods.installFix` 与 `instance.repairCore` 的下载、校验与落盘（见 .hpp）。
 *
 * 只写活动事务的工作区：先解析下载地址，再逐个下载到暂存目录、按平台哈希校验，
 * 全部通过后才复制进 `mods/`。写入失败时先清理新文件，再恢复旧文件，不碰原实例。
 */

#include "AgentModToolEngine.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentModToolEngineInternals.hpp"
#include "AgentPaths.hpp"
#include "AgentRepairTransaction.hpp"
#include "operations/ModDeclarations.hpp"
#include "operations/ModVersionDeclaration.hpp"
#include "util/AppPaths.hpp"
#include "util/Elevation.hpp"
#include "util/ZipUtil.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>
#include <QTemporaryDir>
#include <QUuid>

using namespace AgentModToolEngineInternals;

namespace {

constexpr int kMaxInstallFiles = 10;
constexpr qint64 kMaxInstallBytes = 500ll * 1024 * 1024;
constexpr qint64 kMaxSingleDownloadBytes = 100ll * 1024 * 1024;

bool safeFileName(const QString &fileName) {
    return !fileName.isEmpty() && fileName.size() <= 200 &&
           !fileName.contains(QLatin1Char('/')) && !fileName.contains(QLatin1Char('\\')) &&
           fileName != QStringLiteral(".") && fileName != QStringLiteral("..") &&
           fileName.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive);
}

bool isModArchiveName(const QString &fileName) {
    return fileName.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive) ||
           fileName.endsWith(QStringLiteral(".jar.disabled"), Qt::CaseInsensitive);
}

/// 读一批 JAR 的声明（只读条目，不算哈希；读不动的条目全跳过）。
QHash<QString, ModDeclarations::Mod> readJarDeclarations(const QStringList &paths) {
    QHash<QString, ModDeclarations::Mod> result;
    if (paths.isEmpty()) return result;
    QStringList archives;
    for (const QString &path : paths) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) continue;
        const QByteArray magic = file.read(4);
        if (magic.startsWith("PK\x03\x04") || magic.startsWith("PK\x05\x06")) {
            archives.append(path);
        }
    }
    if (archives.isEmpty()) return result;
    QString batchProblem;
    const QHash<QString, ZipUtil::ArchiveMetadata> metadata =
        ZipUtil::readMetadataBatch(archives, ModDeclarations::metadataEntries(), &batchProblem);
    for (const QString &path : archives) {
        const ZipUtil::ArchiveMetadata record = metadata.value(path);
        if (!record.problem.isEmpty() || record.entries.isEmpty()) continue;
        ModDeclarations::Mod mod;
        ModDeclarations::parse(QFileInfo(path).fileName(), record.entries, record.entryProblems,
                               &mod);
        result.insert(path, mod);
    }
    return result;
}

bool declarationHasModId(const ModDeclarations::Mod &mod, const QString &modId) {
    if (modId.trimmed().isEmpty()) return false;
    if (mod.modId.compare(modId, Qt::CaseInsensitive) == 0) return true;
    for (const QString &provided : mod.providedIds) {
        if (provided.compare(modId, Qt::CaseInsensitive) == 0) return true;
    }
    return false;
}

QString sha256Of(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return QString();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file)) return QString();
    return QString::fromLatin1(hash.result().toHex());
}

/// 比较两个声明版本：返回 true 且写入 *cmpOut（-1/0/1）。无法比较时返回 false。
bool compareDeclaredVersion(const QString &left, const QString &right, int *cmpOut) {
    const QString l = left.trimmed();
    const QString r = right.trimmed();
    if (l.isEmpty() || r.isEmpty() || l.startsWith(QStringLiteral("${")) ||
        r.startsWith(QStringLiteral("${"))) {
        return false;
    }
    const auto lv = ModVersionDeclaration::parseVersion(l);
    const auto rv = ModVersionDeclaration::parseVersion(r);
    if (lv.has_value() && rv.has_value()) {
        if (cmpOut != nullptr) *cmpOut = ModVersionDeclaration::compareVersions(*lv, *rv);
        return true;
    }
    if (ModVersionDeclaration::compareNumericOrPrefixed(l, r, cmpOut)) return true;
    if (l.compare(r, Qt::CaseInsensitive) == 0) {
        if (cmpOut != nullptr) *cmpOut = 0;
        return true;
    }
    return false;
}

}  // namespace

AgentToolResult AgentModToolEngine::startInstall(const Pending &pending) {
    if (m_active || !m_readRuns.isEmpty()) {
        // #498/#499：审批后目标已被别的作业或只读联网任务占用 —— 直接报冲突，不再假挂起。
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "已有一个模组任务在运行。"),
                           QStringLiteral("transaction_conflict"));
    }
    Run run;
    run.pending = pending;
    run.generation = ++m_generation;
    m_active = true;
    run.stagingDir = AgentPaths::modStagingDir() + QLatin1Char('/') + run.pending.transactionId +
                     QLatin1Char('-') + QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_run = run;  // 取消时也要能找到本次安装的暂存目录。
    if (!QDir().mkpath(run.stagingDir)) {
        // 先返回 Pending 再由事件队列交付失败，避免 AgentLoop 丢结果挂死。
        post([this, run] {
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "无法创建暂存目录，未下载任何文件。"));
        });
        return pendingResult(QCoreApplication::translate("AgentModToolEngine", "正在解析下载地址…"));
    }
    resolveNext(run);
    return pendingResult(QCoreApplication::translate("AgentModToolEngine", "正在解析下载地址…"));
}

void AgentModToolEngine::resolveNext(Run run) {
    if (!runAlive(run)) return;
    const Pending &pending = run.pending;
    const QString source = pending.source.isEmpty() ? QStringLiteral("modrinth") : pending.source;
    QString projectId;
    QString expectedSha1;
    if (run.resolveIndex == 0) {
        projectId = pending.projectId;
        expectedSha1 = pending.expectedSha1;
    } else {
        if (!pending.installDependencies) {
            downloadNext(run);
            return;
        }
        const QStringList dependencies = run.targets.constFirst().requiredProjectIds;
        const int index = run.resolveIndex - 1;
        if (index >= dependencies.size() || run.targets.size() >= kMaxInstallFiles) {
            downloadNext(run);
            return;
        }
        projectId = dependencies.at(index);
    }
    QString problem;
    const bool started = m_modHost->resolveModTarget(
        pending.context.instanceId, projectId,
        run.resolveIndex == 0 ? pending.versionId : QString(), expectedSha1, source,
        [this, run, alive = m_alive](const AgentHostModTarget &target, const QString &problem) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            post([this, run, target, problem] { onResolved(run, target, problem); });
        },
        &problem);
    if (!started) {
        const QString err = problem.isEmpty()
                                ? QCoreApplication::translate("AgentModToolEngine", "解析下载地址失败，未下载任何文件。")
                                : problem;
        post([this, run, err] {
            finishWithError(run, Agent::ErrorKind::ToolError, err, QStringLiteral("network_error"));
        });
    }
}

void AgentModToolEngine::onResolved(Run run, const AgentHostModTarget &target,
                                    const QString &problem) {
    if (!runAlive(run)) return;
    if (!problem.isEmpty()) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        QCoreApplication::translate("AgentModToolEngine", "解析下载地址失败：%1（未下载任何文件）").arg(problem),
                        QStringLiteral("network_error"));
        return;
    }
    if (!safeFileName(target.fileName)) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        QCoreApplication::translate("AgentModToolEngine", "平台给的文件名不合法，拒绝写入。"),
                        QStringLiteral("integrity_failure"));
        return;
    }
    if (!run.pending.expectedSha1.isEmpty() && run.resolveIndex == 0 &&
        target.sha1.compare(run.pending.expectedSha1, Qt::CaseInsensitive) != 0) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        QCoreApplication::translate("AgentModToolEngine", "平台记录的哈希与 expectedSha1 不一致，拒绝下载。"),
                        QStringLiteral("invalid_arguments"));
        return;
    }
    if (target.size > 0 && target.size > kMaxSingleDownloadBytes) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        QCoreApplication::translate("AgentModToolEngine", "文件超过 100 MB，不在自动修复范围内。"),
                        QStringLiteral("unsupported_operation"));
        return;
    }
    AgentHostModTarget resolved = target;
    if (resolved.source.trimmed().isEmpty()) {
        resolved.source = run.pending.source.isEmpty() ? QStringLiteral("modrinth")
                                                       : run.pending.source;
    }
    run.targets.append(resolved);
    ++run.resolveIndex;
    resolveNext(run);
}

void AgentModToolEngine::downloadNext(Run run) {
    if (!runAlive(run)) return;
    if (run.downloadIndex >= run.targets.size()) {
        qint64 total = 0;
        for (const AgentHostModTarget &target : run.targets) {
            if (target.size > 0) total += target.size;
        }
        if (total > kMaxInstallBytes) {
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "这一批超过 500 MB，整批拒绝，工作区未改动。"),
                            QStringLiteral("unsupported_operation"));
            return;
        }
        copyStagedIntoWorkspace(run);
        return;
    }
    if (!run.workspaceSha1Indexed) {
        const QString modsDir = workspaceModsDir(run.pending.workspace);
        const QFileInfoList entries =
            QDir(modsDir).entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo &entry : entries) {
            if (!entry.fileName().endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive)) continue;
            if (run.pending.replaceFiles.contains(entry.fileName(), Qt::CaseInsensitive)) continue;
            const QString sha1 = sha1OfFile(entry.absoluteFilePath()).toLower();
            if (!sha1.isEmpty() && !run.workspaceSha1ToFile.contains(sha1)) {
                run.workspaceSha1ToFile.insert(sha1, entry.fileName());
            }
        }
        run.workspaceSha1Indexed = true;
    }
    const AgentHostModTarget target = run.targets.at(run.downloadIndex);
    // 下载前先按工作区全量 SHA-1 去重：同文件名同哈希沿用原幂等逻辑；
    // 异名同哈希保留原文件名不改名（前置直接跳过，主目标保留原文件供读声明）。
    if (!target.sha1.trimmed().isEmpty()) {
        const QString modsDir = workspaceModsDir(run.pending.workspace);
        const QString expectedSha1 = target.sha1.trimmed().toLower();
        const QString existingPath = modsDir + QLatin1Char('/') + target.fileName;
        if (QFileInfo(existingPath).isFile() &&
            sha1OfFile(existingPath).toLower() == expectedSha1) {
            Run next = run;
            next.staged.append(qMakePair(target, existingPath));
            ++next.downloadIndex;
            downloadNext(next);
            return;
        }
        const QString matchedName = run.workspaceSha1ToFile.value(expectedSha1);
        if (!matchedName.isEmpty()) {
            Run next = run;
            if (run.downloadIndex > 0) {
                next.preSkippedDependencies.append(QJsonObject{
                    {QStringLiteral("fileName"), target.fileName},
                    {QStringLiteral("keptFileName"), matchedName},
                    {QStringLiteral("reason"), QStringLiteral("same_sha1")}});
            } else {
                next.keptBySameSha1.insert(target.fileName, matchedName);
                next.staged.append(qMakePair(target, modsDir + QLatin1Char('/') + matchedName));
            }
            ++next.downloadIndex;
            downloadNext(next);
            return;
        }
    }
    QString problem;
    const bool started = m_modHost->downloadModFile(
        target, run.stagingDir,
        [this, run, target, alive = m_alive](const AgentModHost::DownloadOutcome &outcome) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            post([this, run, target, outcome] {
                if (!runAlive(run)) return;
                if (!outcome.ok) {
                    finishWithError(run, Agent::ErrorKind::ToolError,
                                    QCoreApplication::translate("AgentModToolEngine", "下载失败：%1（整批停止，工作区未改动）")
                                        .arg(outcome.problem),
                                    QStringLiteral("network_error"));
                    return;
                }
                if (!target.sha1.isEmpty() &&
                    outcome.sha1.compare(target.sha1, Qt::CaseInsensitive) != 0) {
                    finishWithError(run, Agent::ErrorKind::ToolError,
                                    QCoreApplication::translate("AgentModToolEngine", "下载回来的哈希与平台记录不一致（%1），整批停止。")
                                        .arg(target.fileName),
                                    QStringLiteral("integrity_failure"));
                    return;
                }
                if (target.size > 0 && outcome.bytes != target.size) {
                    finishWithError(run, Agent::ErrorKind::ToolError,
                                    QCoreApplication::translate("AgentModToolEngine", "下载文件的大小与平台记录不一致（%1），整批停止。")
                                        .arg(target.fileName),
                                    QStringLiteral("integrity_failure"));
                    return;
                }
                Run next = run;
                next.staged.append(qMakePair(target, outcome.stagedPath));
                ++next.downloadIndex;
                downloadNext(next);
            });
        },
        &problem);
    if (!started) {
        const QString err = problem.isEmpty()
                                ? QCoreApplication::translate("AgentModToolEngine", "下载未能开始，未写入任何文件。")
                                : problem;
        post([this, run, err] {
            finishWithError(run, Agent::ErrorKind::ToolError, err, QStringLiteral("network_error"));
        });
    }
}

void AgentModToolEngine::copyStagedIntoWorkspace(Run run) {
    if (!runAlive(run)) return;
    const QString modsDir = workspaceModsDir(run.pending.workspace);
    if (!QDir().mkpath(modsDir)) {
        finishWithError(run, Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "无法创建工作区 mods 目录。"));
        return;
    }

    // 现有工作区里的 .jar / .jar.disabled：按 mod id 与待写入文件比对，同 mod id 的旧文件
    // 自动进入替换列表；不按文件名猜版本。
    const QStringList existingNames = [&] {
        QStringList names;
        const QFileInfoList entries =
            QDir(modsDir).entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo &entry : entries) {
            // 上限看的是**已经收进来的名字数**：写成 `entries.size()` 的话，mods/ 超过上限的
            // 整合包在第 0 次迭代就 break，返回空表 —— 后面整段防重与同 mod id 替换全失效。
            if (names.size() >= kMaxModFiles) break;
            if (!isModArchiveName(entry.fileName())) continue;
            names.append(entry.fileName());
        }
        if (names.size() > kMaxModFiles) names = names.mid(0, kMaxModFiles);
        return names;
    }();
    QStringList existingPaths;
    for (const QString &name : existingNames) existingPaths.append(modsDir + QLatin1Char('/') + name);
    const QHash<QString, ModDeclarations::Mod> existingDeclarations =
        readJarDeclarations(existingPaths);

    QStringList stagedPaths;
    for (const auto &staged : run.staged) stagedPaths.append(staged.second);
    const QHash<QString, ModDeclarations::Mod> stagedDeclarations =
        readJarDeclarations(stagedPaths);

    QStringList installedNames;
    QStringList targetModIds;
    QList<QPair<AgentHostModTarget, QString>> activeStaged;
    QJsonArray skippedDependencies = run.preSkippedDependencies;
    const ModDeclarations::Mod mainDeclaration =
        run.staged.isEmpty() ? ModDeclarations::Mod{}
                             : stagedDeclarations.value(run.staged.constFirst().second);
    // 本事务已经改过的文件（不在基线里，或与基线哈希不同）：计划里显式选定的版本，
    // 自动补的前置不能拿平台最新版把它盖掉。基线读不到、或事务没把 mods 纳入范围时按老行为处理，不猜。
    QJsonObject baseline;
    if (!run.pending.transactionId.isEmpty()) {
        AgentRepairTransactionStore store;
        AgentRepairTransactionRecord record;
        QString storeProblem;
        if (store.load(run.pending.transactionId, &record, &storeProblem)) {
            baseline = record.baseline;
        }
    }
    bool baselineCoversMods = false;
    for (auto it = baseline.constBegin(); it != baseline.constEnd(); ++it) {
        if (it.key().startsWith(QStringLiteral("mods/"))) {
            baselineCoversMods = true;
            break;
        }
    }
    const auto changedByTransaction = [&](const QString &name) {
        if (!baselineCoversMods) return false;
        const QString before = baseline.value(QStringLiteral("mods/") + name).toString();
        if (before.isEmpty()) return true;   // 基线里没有：本次事务新增的
        const QString current = sha256Of(modsDir + QLatin1Char('/') + name);
        return current.isEmpty() || current != before;
    };
    for (int index = 0; index < run.staged.size(); ++index) {
        const auto &staged = run.staged.at(index);
        const AgentHostModTarget &target = staged.first;
        QString modId = target.modId.trimmed();
        if (modId.isEmpty()) {
            modId = stagedDeclarations.value(staged.second).modId.trimmed();
        }
        // 自动补的前置（targets[1..]）：
        // 1) 遇到本事务已经改过的同 mod id 文件：保留那个文件（changed_by_transaction）。
        // 2) 遇到工作区已启用的同 mod id 文件且版本满足主目标要求且不低于平台目标：保留已有文件（already_installed）。
        // 模型点名要删的旧文件（replace）不在此列。
        if (index > 0 && !modId.isEmpty()) {
            const QString expectedTargetSha1 = target.sha1.trimmed().toLower();
            const QString sameNamePath = modsDir + QLatin1Char('/') + target.fileName;
            const bool exactSameInstalled =
                !expectedTargetSha1.isEmpty() && QFileInfo(sameNamePath).isFile() &&
                sha1OfFile(sameNamePath).toLower() == expectedTargetSha1;
            QString kept;
            QString keptReason;
            const QString targetVersion =
                !stagedDeclarations.value(staged.second).version.trimmed().isEmpty()
                    ? stagedDeclarations.value(staged.second).version.trimmed()
                    : target.versionNumber.trimmed();
            if (!exactSameInstalled) {
                for (const QString &name : existingNames) {
                    if (run.pending.replaceFiles.contains(name, Qt::CaseInsensitive)) continue;
                    const bool isEnabled = name.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive);
                    const ModDeclarations::Mod existingDecl =
                        existingDeclarations.value(modsDir + QLatin1Char('/') + name);
                    // 先按内存里的声明筛同 mod id，再算哈希：只有真撞上的那几个文件才读盘。
                    if (!declarationHasModId(existingDecl, modId)) continue;
                    if (changedByTransaction(name)) {
                        kept = name;
                        keptReason = QStringLiteral("changed_by_transaction");
                        break;
                    }
                    if (!isEnabled) continue;
                    const QString existingVersion =
                        existingDecl.providedVersions.contains(modId.toLower())
                            ? existingDecl.providedVersions.value(modId.toLower()).trimmed()
                            : existingDecl.version.trimmed();
                    bool blockedByMainRange = false;
                    for (const ModDeclarations::RequiredDependency &req :
                         mainDeclaration.requiredDependencies) {
                        if (req.id.compare(modId, Qt::CaseInsensitive) != 0) continue;
                        const QString range = req.range.trimmed();
                        if (range.isEmpty() || range == QStringLiteral("*") ||
                            existingVersion.isEmpty()) {
                            continue;
                        }
                        const ModDeclarations::Declaration *mainChoice =
                            mainDeclaration.declarations.isEmpty()
                                ? nullptr
                                : &mainDeclaration.declarations.constFirst();
                        const auto syntax = ModVersionDeclaration::declarationSyntax(
                            mainChoice != nullptr && mainChoice->mavenRanges,
                            mainChoice != nullptr &&
                                (mainChoice->loader == ModDeclarations::Loader::Fabric ||
                                 mainChoice->loader == ModDeclarations::Loader::Quilt));
                        if (ModVersionDeclaration::matches(QJsonValue(range), existingVersion, syntax) ==
                            ModVersionDeclaration::Match::No) {
                            blockedByMainRange = true;
                            break;
                        }
                    }
                    if (blockedByMainRange) continue;
                    int cmp = 0;
                    if (compareDeclaredVersion(existingVersion, targetVersion, &cmp) && cmp >= 0) {
                        kept = name;
                        keptReason = QStringLiteral("already_installed");
                        break;
                    }
                }
            }
            if (!kept.isEmpty()) {
                skippedDependencies.append(
                    QJsonObject{{QStringLiteral("fileName"), target.fileName},
                                {QStringLiteral("keptFileName"), kept},
                                {QStringLiteral("reason"), keptReason}});
                continue;
            }
        }
        activeStaged.append(staged);
        installedNames.append(run.keptBySameSha1.value(target.fileName, target.fileName));
        if (!modId.isEmpty() && !targetModIds.contains(modId, Qt::CaseInsensitive)) {
            targetModIds.append(modId);
        }
    }

    QStringList skippedExisting;
    for (const auto &staged : activeStaged) {
        const AgentHostModTarget &target = staged.first;
        const QString keptName = run.keptBySameSha1.value(target.fileName);
        if (!keptName.isEmpty()) {
            skippedExisting.append(keptName);
            continue;
        }
        const QString destination = modsDir + QLatin1Char('/') + target.fileName;
        if (!QFileInfo::exists(destination)) {
            continue;
        }
        const QString expected = target.sha1.trimmed().toLower();
        const QString destinationSha1 = sha1OfFile(destination).toLower();
        if (!expected.isEmpty() && destinationSha1 == expected) {
            // 同文件名同哈希：重复安装是幂等的，不覆盖也不报错。
            skippedExisting.append(target.fileName);
            continue;
        }
        // 同 mod id 的旧文件（哪怕同名）由自动替换清掉，随后再写入新文件。
        bool sameModId = false;
        for (const QString &modId : targetModIds) {
            if (declarationHasModId(existingDeclarations.value(destination), modId)) {
                sameModId = true;
                break;
            }
        }
        if (!sameModId) {
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine",
                                                       "工作区中已存在 %1，拒绝覆盖（已撤销本次复制的文件）。")
                                .arg(target.fileName),
                            QStringLiteral("invalid_arguments"));
            return;
        }
    }

    // 自动替换：工作区里与任一目标同 mod id 的旧文件；同文件名同哈希已跳过的除外。
    QStringList autoReplaceNames;
    for (const QString &name : existingNames) {
        if (skippedExisting.contains(name, Qt::CaseInsensitive)) continue;
        const ModDeclarations::Mod declaration =
            existingDeclarations.value(modsDir + QLatin1Char('/') + name);
        bool matches = false;
        for (const QString &modId : targetModIds) {
            if (declarationHasModId(declaration, modId)) {
                matches = true;
                break;
            }
        }
        if (matches && !autoReplaceNames.contains(name, Qt::CaseInsensitive)) {
            autoReplaceNames.append(name);
        }
    }

    QStringList replaceNames;
    QStringList replaced;
    QStringList replaceSkipped;
    for (const QString &name : autoReplaceNames) {
        if (!replaceNames.contains(name, Qt::CaseInsensitive)) replaceNames.append(name);
    }
    for (const QString &name : run.pending.replaceFiles) {
        const QString path = modsDir + QLatin1Char('/') + name;
        if (installedNames.contains(name, Qt::CaseInsensitive) || !QFileInfo(path).isFile()) {
            replaceSkipped.append(name);
            continue;
        }
        if (!replaceNames.contains(name, Qt::CaseInsensitive)) replaceNames.append(name);
    }

    QTemporaryDir rollbackDir(QFileInfo(modsDir).absolutePath() +
                              QStringLiteral("/.wtfml-mod-replace-XXXXXX"));
    QStringList copied;
    const auto failInstall = [&](const QString &reason, const QString &errorCode = {},
                                 const QString &temp = {}) {
        bool cleaned = temp.isEmpty() || !QFileInfo::exists(temp) || QFile::remove(temp);
        // 已落盘的新版可能占着旧版的原路径。先清理本次写入，再把旧文件移回去。
        for (auto it = copied.crbegin(); it != copied.crend(); ++it) {
            cleaned &= !QFileInfo::exists(*it) || QFile::remove(*it);
        }
        bool restored = true;
        for (auto it = replaced.crbegin(); it != replaced.crend(); ++it) {
            restored &= QFile::rename(rollbackDir.filePath(*it), modsDir + QLatin1Char('/') + *it);
        }
        if (!restored) rollbackDir.setAutoRemove(false);
        const QString message = cleaned && restored
            ? QCoreApplication::translate("AgentModToolEngine", "%1。已撤销本次安装。").arg(reason)
            : QCoreApplication::translate("AgentModToolEngine", "%1。工作区恢复未完成，请回滚修复事务。").arg(reason);
        finishWithError(run, Agent::ErrorKind::ToolError, message, errorCode);
    };

    for (const QString &name : replaceNames) {
        const QString path = modsDir + QLatin1Char('/') + name;
        if (!QFileInfo(path).isFile()) continue;
        if (rollbackDir.isValid() && QFile::rename(path, rollbackDir.filePath(name))) {
            replaced.append(name);
            continue;
        }
        failInstall(QCoreApplication::translate("AgentModToolEngine", "无法替换旧模组 %1").arg(name));
        return;
    }

    for (const auto &staged : activeStaged) {
        const AgentHostModTarget &target = staged.first;
        const QString actualName = run.keptBySameSha1.value(target.fileName, target.fileName);
        if (skippedExisting.contains(actualName, Qt::CaseInsensitive)) continue;
        const QString source = staged.second;
        const QString destination = modsDir + QLatin1Char('/') + target.fileName;
        const QString temp =
            destination + QStringLiteral(".wtfml-tmp-") +
            QUuid::createUuid().toString(QUuid::WithoutBraces);
        if (!QFile::copy(source, temp)) {
            failInstall(QCoreApplication::translate("AgentModToolEngine", "复制 %1 失败").arg(target.fileName),
                        {}, temp);
            return;
        }
        const QString copiedSha1 = sha1OfFile(temp);
        if (!target.sha1.isEmpty() &&
            copiedSha1.compare(target.sha1, Qt::CaseInsensitive) != 0) {
            failInstall(QCoreApplication::translate("AgentModToolEngine", "复制后校验 %1 失败").arg(target.fileName),
                        QStringLiteral("integrity_failure"), temp);
            return;
        }
        if (QFileInfo::exists(destination) || !QFile::rename(temp, destination)) {
            failInstall(QCoreApplication::translate("AgentModToolEngine", "落盘 %1 失败").arg(target.fileName),
                        {}, temp);
            return;
        }
        copied.append(destination);
    }
    cleanupStaging(run.stagingDir);
    QJsonArray installed;
    for (const auto &staged : activeStaged) {
        const AgentHostModTarget &target = staged.first;
        const QString actualName = run.keptBySameSha1.value(target.fileName, target.fileName);
        installed.append(QJsonObject{{QStringLiteral("fileName"), actualName},
                                     {QStringLiteral("projectId"), target.projectId},
                                     {QStringLiteral("versionId"), target.versionId},
                                     {QStringLiteral("versionNumber"), target.versionNumber},
                                     {QStringLiteral("source"), target.source},
                                     {QStringLiteral("sha1"), target.sha1},
                                     {QStringLiteral("bytes"), double(target.size)}});
    }
    const bool alreadyInstalled = !activeStaged.isEmpty() &&
                                  skippedExisting.size() == activeStaged.size();
    const QString sourceEcho =
        run.pending.source.isEmpty() ? QStringLiteral("modrinth") : run.pending.source;
    const QJsonObject data{{QStringLiteral("transactionId"), run.pending.transactionId},
                           {QStringLiteral("workspaceId"), run.pending.workspace.id},
                           {QStringLiteral("source"), sourceEcho},
                           {QStringLiteral("installed"), installed},
                           {QStringLiteral("replaced"), QJsonArray::fromStringList(replaced)},
                           {QStringLiteral("replaceSkipped"),
                            QJsonArray::fromStringList(replaceSkipped)},
                           {QStringLiteral("skippedExisting"),
                            QJsonArray::fromStringList(skippedExisting)},
                           {QStringLiteral("skippedDependencies"), skippedDependencies},
                           {QStringLiteral("alreadyInstalled"), alreadyInstalled},
                           {QStringLiteral("dependenciesFetched"), int(run.targets.size()) - 1},
                           {QStringLiteral("note"),
                            QStringLiteral("Only modified the transaction workspace; inspect with repair.diff, "
                                           "verify with repair.verify, and commit or roll back with repair.finish.")}};
    QString summary;
    if (alreadyInstalled) {
        summary = QCoreApplication::translate(
                      "AgentModToolEngine",
                      "模组已存在：%1 个文件哈希与平台一致，未重复写入")
                      .arg(skippedExisting.size());
    } else if (replaced.isEmpty()) {
        summary = skippedExisting.isEmpty()
                      ? QCoreApplication::translate("AgentModToolEngine", "模组修复：%1 个文件已写入工作区")
                            .arg(copied.size())
                      : QCoreApplication::translate(
                            "AgentModToolEngine",
                            "模组修复：%1 个文件已写入工作区，跳过 %2 个已存在文件")
                            .arg(copied.size())
                            .arg(skippedExisting.size());
    } else {
        summary = skippedExisting.isEmpty()
                      ? QCoreApplication::translate(
                            "AgentModToolEngine",
                            "模组修复：%1 个文件已写入工作区，删除 %2 个旧文件")
                            .arg(copied.size())
                            .arg(replaced.size())
                      : QCoreApplication::translate(
                            "AgentModToolEngine",
                            "模组修复：%1 个文件已写入工作区，跳过 %2 个已存在文件，删除 %3 个旧文件")
                            .arg(copied.size())
                            .arg(skippedExisting.size())
                            .arg(replaced.size());
    }
    if (!skippedDependencies.isEmpty()) {
        summary += QCoreApplication::translate(
                       "AgentModToolEngine",
                       "；保留本事务已改过的 %1 个同 mod id 前置文件（skippedDependencies）")
                       .arg(skippedDependencies.size());
    }
    finishWithData(run, data, summary);
}

AgentToolResult AgentModToolEngine::startRepairCore(const Pending &pending) {
    if (m_active || !m_readRuns.isEmpty()) {
        // #498/#499：审批后目标已被别的作业或只读联网任务占用 —— 直接报冲突，不再假挂起。
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "已有一个模组任务在运行。"),
                           QStringLiteral("transaction_conflict"));
    }
    Run run;
    run.pending = pending;
    run.generation = ++m_generation;
    m_run = run;
    m_active = true;
    QString problem;
    const bool started = m_modHost->repairCoreFiles(
        pending.context.instanceId, pending.flaggedPaths,
        [this, run, alive = m_alive](const AgentModHost::RepairOutcome &outcome) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            post([this, run, outcome] {
                if (!runAlive(run)) return;
                if (!outcome.ok) {
                    // 失败分两类：写盘被 ACL 拦住（要管理员，用户点一下就能继续）与真的下载/网络
                    // 失败（可以重试）。以前一律算 network_error，于是“没权限”被说成“网络错” ——
                    // 模型和用户都无从下手。
                    const bool denied =
                        Elevation::probeWrite(AppPaths::minecraftDir(), nullptr) ==
                        Elevation::WriteAccess::Denied;
                    QJsonObject extra;
                    if (denied) {
                        extra.insert(QStringLiteral("path"), AppPaths::minecraftDir());
                        extra.insert(QStringLiteral("operation"),
                                     QStringLiteral("instance.repairCore"));
                    }
                    QString problem = outcome.problem.isEmpty()
                                          ? QCoreApplication::translate("AgentModToolEngine",
                                                                        "核心文件修复失败。")
                                          : outcome.problem;
                    if (denied) {
                        problem += QLatin1Char('\n') +
                                   QCoreApplication::translate(
                                       "AgentModToolEngine",
                                       "游戏目录当前为只读权限，需要管理员授权才能写入。");
                    }
                    finishWithError(run, Agent::ErrorKind::ToolError, problem,
                                    denied ? QStringLiteral("elevation_required")
                                           : QStringLiteral("network_error"),
                                    extra);
                    return;
                }
                const QJsonArray changed =
                    QJsonArray::fromStringList(outcome.changedFiles);
                const QJsonObject profile = outcome.profile.toJson();
                QJsonObject data{{QStringLiteral("repaired"), true},
                                 {QStringLiteral("changedFiles"), changed},
                                 {QStringLiteral("profile"), profile},
                                 {QStringLiteral("note"),
                                  QStringLiteral("Queued missing or hash-mismatched files for download and "
                                                 "awaited completion; run instance.integrity again to recheck "
                                                 "category counts.")}};
                QString summary;
                if (!outcome.changedFiles.isEmpty()) {
                    summary = QCoreApplication::translate(
                        "AgentModToolEngine", "核心文件已按官方大小与 SHA-1 修复完成。");
                } else if (outcome.profile.declarationMissing() > 0) {
                    summary = QCoreApplication::translate(
                                  "AgentModToolEngine",
                                  "未发现可补的文件（profile 有 %1 项声明缺失）。")
                                  .arg(outcome.profile.declarationMissing());
                    data.insert(QStringLiteral("nextStep"),
                                QStringLiteral("loader.install / loader.attach"));  // i18n-ignore
                    summary += QCoreApplication::translate(
                        "AgentModToolEngine",
                        " 可先用 loader.install 重装加载器，再用 loader.attach 切换。");
                } else if (outcome.profile.fileMissing() > 0) {
                    summary = QCoreApplication::translate(
                                  "AgentModToolEngine",
                                  "未发现可补的文件（profile 有 %1 个文件缺失）。")
                                  .arg(outcome.profile.fileMissing());
                } else {
                    summary = QCoreApplication::translate(
                        "AgentModToolEngine", "未发现可补的文件。");
                }
                finishWithData(run, data, summary);
            });
        },
        &problem);
    if (!started) {
        const QString err = problem.isEmpty()
                                ? QCoreApplication::translate("AgentModToolEngine", "核心文件修复未能开始。")
                                : problem;
        post([this, run, err] {
            finishWithError(run, Agent::ErrorKind::ToolError, err,
                            QStringLiteral("missing_required_context"));
        });
    }
    return pendingResult(QCoreApplication::translate("AgentModToolEngine", "正在修复核心文件…"));
}

AgentToolResult AgentModToolEngine::requestRepairCore(const Agent::ToolCall &call,
                                                      const AgentToolContext &context) {
    QString problem;
    Pending pending;
    pending.call = call;
    pending.context = context;
    AgentRepairTransactionStore transactions;
    AgentRepairTransactionRecord active;
    if (transactions.activeForInstance(context.instanceId, &active, &problem)) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentModToolEngine", "事务活动期间不能改共享库/资源；先提交或回滚事务。"),
            QStringLiteral("transaction_conflict"));
    }
    if (m_modHost == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "模组宿主未接入。"),
                           QStringLiteral("missing_required_context"));
    }
    pending.job = Job::RepairCore;
    const QString summary = QCoreApplication::translate("AgentModToolEngine", "重下实例 %1 的客户端 jar、库和资源索引").arg(context.instanceName);
    const QString preview =
        QCoreApplication::translate("AgentModToolEngine", "按实例声明的官方大小与 SHA-1 校验并重下；会动全体版本共用的 libraries/ 与 assets/。");
    AgentApprovalPolicy::Context policyContext;
    policyContext.sessionId = context.sessionId;
    policyContext.instanceId = context.instanceId;
    policyContext.strictEgress = context.strictEgress;
    policyContext.permissionMode = context.permissionMode;
    policyContext.checkPreconditions = false;
    const AgentApprovalPolicy::Verdict verdict =
        AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? QStringLiteral("permission_denied")
                               : QStringLiteral("unsupported_operation"));
    }
    return approvalRequired(pending,
                       QCoreApplication::translate("AgentModToolEngine", "修复游戏核心文件"),
                       summary, preview,
                            QCoreApplication::translate("AgentModToolEngine", "共享库/资源不保留旧副本；失败时按官方哈希重下。"),
                            QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                                        {QStringLiteral("decision"), QStringLiteral("auto")},
                                        {QStringLiteral("reason"), QCoreApplication::translate("AgentModToolEngine", "只从官方源重下")},
                                        {QStringLiteral("redactionHits"), 0}});
}
