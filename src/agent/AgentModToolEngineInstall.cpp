/**
 * @file AgentModToolEngineInstall.cpp
 * @brief `mods.installFix` 与 `instance.repairCore` 的下载、校验与落盘（见 .hpp）。
 *
 * 只写活动事务的工作区：先解析下载地址，再逐个下载到暂存目录、按平台哈希校验，
 * 全部通过后才复制进 `mods/`；任何一步失败都撤销本次复制，不碰原实例。
 */

#include "AgentModToolEngine.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentModToolEngineInternals.hpp"
#include "AgentPaths.hpp"
#include "AgentRepairTransaction.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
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

}  // namespace

void AgentModToolEngine::startInstall(const Pending &pending) {
    if (m_active) {
        return;  // 审批后目标已被别的作业占用：不交付（调用方已收到 Pending 之外的结果）
    }
    Run run;
    run.pending = pending;
    run.generation = ++m_generation;
    m_run = run;
    m_active = true;
    run.stagingDir = AgentPaths::modStagingDir() + QLatin1Char('/') + run.pending.transactionId +
                     QLatin1Char('-') + QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (!QDir().mkpath(run.stagingDir)) {
        finishWithError(run, Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "建不出暂存目录，未下载任何文件。"));
        return;
    }
    resolveNext(run);
}

void AgentModToolEngine::resolveNext(Run run) {
    if (!runAlive(run)) return;
    const Pending &pending = run.pending;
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
        run.resolveIndex == 0 ? pending.versionId : QString(), expectedSha1,
        [this, run](const AgentHostModTarget &target, const QString &problem) {
            post([this, run, target, problem] { onResolved(run, target, problem); });
        },
        &problem);
    if (!started) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "解析下载地址失败，未下载任何文件。") : problem,
                        QStringLiteral("network_error"));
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
    run.targets.append(target);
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
    const AgentHostModTarget target = run.targets.at(run.downloadIndex);
    QString problem;
    const bool started = m_modHost->downloadModFile(
        target, run.stagingDir,
        [this, run, target](const AgentModHost::DownloadOutcome &outcome) {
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
                Run next = run;
                next.staged.append(qMakePair(target, outcome.stagedPath));
                ++next.downloadIndex;
                downloadNext(next);
            });
        },
        &problem);
    if (!started) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "下载没有开始，未写任何文件。") : problem,
                        QStringLiteral("network_error"));
    }
}

void AgentModToolEngine::copyStagedIntoWorkspace(Run run) {
    if (!runAlive(run)) return;
    const QString modsDir = workspaceModsDir(run.pending.workspace);
    if (!QDir().mkpath(modsDir)) {
        finishWithError(run, Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "建不出工作区 mods 目录。"));
        return;
    }
    QStringList copied;
    for (const auto &staged : run.staged) {
        const AgentHostModTarget &target = staged.first;
        const QString source = staged.second;
        const QString destination = modsDir + QLatin1Char('/') + target.fileName;
        if (QFileInfo::exists(destination)) {
            for (const QString &path : copied) QFile::remove(path);
            // 目标文件已在工作区里：要么把它列进 `replace`，要么换个版本 —— 改参数能再来。
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "工作区里已经有 %1，拒绝覆盖（已撤销本次复制的文件）。")
                                .arg(target.fileName),
                            QStringLiteral("invalid_arguments"));
            return;
        }
        const QString temp =
            destination + QStringLiteral(".wtfml-tmp-") +
            QUuid::createUuid().toString(QUuid::WithoutBraces);
        if (!QFile::copy(source, temp)) {
            QFile::remove(temp);
            for (const QString &path : copied) QFile::remove(path);
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "复制 %1 失败（已撤销本次复制的文件）。").arg(target.fileName));
            return;
        }
        const QString copiedSha1 = sha1OfFile(temp);
        if (!target.sha1.isEmpty() &&
            copiedSha1.compare(target.sha1, Qt::CaseInsensitive) != 0) {
            QFile::remove(temp);
            for (const QString &path : copied) QFile::remove(path);
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "复制后校验 %1 失败（已撤销本次复制的文件）。")
                                .arg(target.fileName),
                            QStringLiteral("integrity_failure"));
            return;
        }
        if (!QFile::rename(temp, destination)) {
            QFile::remove(temp);
            for (const QString &path : copied) QFile::remove(path);
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "落盘 %1 失败（已撤销本次复制的文件）。").arg(target.fileName));
            return;
        }
        copied.append(destination);
    }
    // 旧版本先移到工作区内的同卷暂存目录。任一项失败时按反向顺序恢复。
    QStringList installedNames;
    for (const auto &staged : run.staged) installedNames.append(staged.first.fileName);
    QStringList replaced;
    QStringList replaceSkipped;
    if (!run.pending.replaceFiles.isEmpty()) {
        QTemporaryDir rollbackDir(QFileInfo(modsDir).absolutePath() +
                                  QStringLiteral("/.wtfml-mod-replace-XXXXXX"));
        for (const QString &name : run.pending.replaceFiles) {
            const QString path = modsDir + QLatin1Char('/') + name;
            if (installedNames.contains(name, Qt::CaseInsensitive) || !QFileInfo(path).isFile()) {
                replaceSkipped.append(name);
                continue;
            }
            if (rollbackDir.isValid() && QFile::rename(path, rollbackDir.filePath(name))) {
                replaced.append(name);
                continue;
            }
            bool restored = true;
            for (auto it = replaced.crbegin(); it != replaced.crend(); ++it) {
                restored &= QFile::rename(rollbackDir.filePath(*it), modsDir + QLatin1Char('/') + *it);
            }
            for (const QString &written : copied) restored &= QFile::remove(written);
            if (!restored) rollbackDir.setAutoRemove(false);
            const QString problem = restored
                ? QCoreApplication::translate("AgentModToolEngine",
                                              "无法替换旧模组 %1，已撤销本次安装。").arg(name)
                : QCoreApplication::translate("AgentModToolEngine",
                                              "无法替换旧模组 %1，工作区恢复未完成。请回滚修复事务。").arg(name);
            finishWithError(run, Agent::ErrorKind::ToolError, problem);
            return;
        }
    }
    cleanupStaging(run.stagingDir);
    QJsonArray installed;
    for (const auto &staged : run.staged) {
        const AgentHostModTarget &target = staged.first;
        installed.append(QJsonObject{{QStringLiteral("fileName"), target.fileName},
                                     {QStringLiteral("projectId"), target.projectId},
                                     {QStringLiteral("versionId"), target.versionId},
                                     {QStringLiteral("versionNumber"), target.versionNumber},
                                     {QStringLiteral("sha1"), target.sha1},
                                     {QStringLiteral("bytes"), double(target.size)}});
    }
    const QJsonObject data{{QStringLiteral("transactionId"), run.pending.transactionId},
                           {QStringLiteral("workspaceId"), run.pending.workspace.id},
                           {QStringLiteral("installed"), installed},
                           {QStringLiteral("replaced"), QJsonArray::fromStringList(replaced)},
                           {QStringLiteral("replaceSkipped"),
                            QJsonArray::fromStringList(replaceSkipped)},
                           {QStringLiteral("dependenciesFetched"), int(run.targets.size()) - 1},
                           {QStringLiteral("note"),
                            QStringLiteral("Only modified the transaction workspace; inspect with repair.diff, "
                                           "verify with repair.verify, and commit or roll back with repair.finish.")}};
    const QString summary = replaced.isEmpty()
                                ? QCoreApplication::translate("AgentModToolEngine", "模组修复：%1 个文件已写进工作区（事务 %2）")
                                      .arg(run.staged.size())
                                      .arg(run.pending.transactionId)
                                : QCoreApplication::translate("AgentModToolEngine", "模组修复：%1 个文件已写进工作区，删掉 %2 个旧文件（事务 %3）")
                                      .arg(run.staged.size())
                                      .arg(replaced.size())
                                      .arg(run.pending.transactionId);
    finishWithData(run, data, summary);
}

void AgentModToolEngine::startRepairCore(const Pending &pending) {
    if (m_active) return;
    Run run;
    run.pending = pending;
    run.generation = ++m_generation;
    m_run = run;
    m_active = true;
    QString problem;
    const bool started = m_modHost->repairCoreFiles(
        pending.context.instanceId, pending.flaggedPaths,
        [this, run](const AgentModHost::RepairOutcome &outcome) {
            post([this, run, outcome] {
                if (!runAlive(run)) return;
                if (!outcome.ok) {
                    // 下载类失败可重试：同一份请求再试一次不封口。
                    finishWithError(run, Agent::ErrorKind::ToolError,
                                    outcome.problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "核心文件修复失败。")
                                                              : outcome.problem,
                                    QStringLiteral("network_error"));
                    return;
                }
                const QJsonObject data{{QStringLiteral("repaired"), true},
                                       {QStringLiteral("note"),
                                        QStringLiteral("Queued missing or hash-mismatched files for download and awaited completion; "
                                                       "run instance.integrity again to recheck category counts.")}};
                finishWithData(run, data,
                               QCoreApplication::translate("AgentModToolEngine", "核心文件已按官方大小与 SHA-1 修复完成。"));
            });
        },
        &problem);
    if (!started) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "核心文件修复没有开始。") : problem,
                        QStringLiteral("missing_required_context"));
    }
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
