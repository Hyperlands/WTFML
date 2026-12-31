/**
 * @file AgentRepairRunner.cpp
 * @brief 修复事务实现（见 .hpp）。
 */

#include "AgentRepairRunner.hpp"

#include "AgentWorkspaceSeed.hpp"

#include "MainWindow.hpp"

#include "agent/AgentBackupIndex.hpp"
#include "agent/AgentPaths.hpp"
#include "launcher/LauncherManager.hpp"
#include "manage/BackupFiles.hpp"
#include "manage/VersionManager.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSet>
#include <QStorageInfo>
#include <QTimer>
#include <QUuid>
#include <QtConcurrent>

#include <memory>

namespace {

constexpr qint64 kTransactionLimitBytes = 16LL * 1024 * 1024 * 1024;
constexpr qint64 kTransactionHeadroomBytes = 1024LL * 1024 * 1024;

QString sha256Of(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file)) return {};
    return QString::fromLatin1(hash.result().toHex());
}

/// 一遍读出两种校验：基线是 SHA-256，备份清单记的是 SHA-1。
bool fileHashes(const QString &path, QString *sha256Out, QString *sha1Out) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    QCryptographicHash sha256(QCryptographicHash::Sha256);
    QCryptographicHash sha1(QCryptographicHash::Sha1);
    while (!file.atEnd()) {
        const QByteArray chunk = file.read(1024 * 1024);
        if (chunk.isEmpty()) return false;
        sha256.addData(chunk);
        sha1.addData(chunk);
    }
    if (sha256Out != nullptr) *sha256Out = QString::fromLatin1(sha256.result().toHex());
    if (sha1Out != nullptr) *sha1Out = QString::fromLatin1(sha1.result().toHex());
    return true;
}

bool safeRelative(const QString &path) {
    if (path.isEmpty() || path.startsWith(QLatin1Char('/')) || path.startsWith(QChar(0x5c))) {
        return false;
    }
    if (path.contains(QStringLiteral("..")) || path.contains(QLatin1Char(':'))) return false;
    return true;
}

bool copyFile(const QString &from, const QString &to) {
    QDir().mkpath(QFileInfo(to).absolutePath());
    QFile source(from);
    if (!source.open(QIODevice::ReadOnly)) return false;
    QSaveFile target(to);
    if (!target.open(QIODevice::WriteOnly)) return false;
    // 流式：回滚可能搬的是几十 MB 的模组 jar，不整份读进内存。
    while (true) {
        const QByteArray chunk = source.read(1024 * 1024);
        if (chunk.isEmpty()) break;
        if (target.write(chunk) != chunk.size()) {
            target.cancelWriting();
            return false;
        }
    }
    if (source.error() != QFileDevice::NoError) {
        target.cancelWriting();
        return false;
    }
    return target.commit();
}

}  // namespace

AgentRepairRunner::AgentRepairRunner(MainWindow *owner, ApplySetting applySetting,
                                     ReadSetting readSetting, QObject *parent)
    : QObject(parent),
      m_owner(owner),
      m_applySetting(std::move(applySetting)),
      m_readSetting(std::move(readSetting)),
      m_workspaces(),
      m_transactions() {}

AgentRepairRunner::~AgentRepairRunner() {
    if (m_cancel) m_cancel->store(true);
    if (m_beginWatcher != nullptr) {
        m_beginWatcher->waitForFinished();
        m_beginWatcher = nullptr;
    }
    if (m_finishWatcher != nullptr) {
        m_finishWatcher->waitForFinished();
        m_finishWatcher = nullptr;
    }
}

bool AgentRepairRunner::begin(const QString &instanceId, const QStringList &scopes,
                              const AgentRepairBudgetRequest &budget,
                              const AgentRepairHost::BeginCompletion &done, QString *problem) {
    if (m_active || m_beginWatcher != nullptr || m_finishWatcher != nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentRepairRunner", "已有事务操作在运行。");
        return false;
    }
    if (m_owner == nullptr || instanceId.isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentRepairRunner", "主窗口或实例未接入。");
        return false;
    }
    const QString sourceRoot = AppPaths::versionDir(instanceId);
    if (!QDir(sourceRoot).exists()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentRepairRunner", "实例目录不存在。");
        return false;
    }
    if (m_owner->m_launcherManager->isVersionRunning(instanceId) ||
        m_owner->installingVersionIds().contains(instanceId)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentRepairRunner", "实例正在运行或安装，不能开始事务。");
        return false;
    }
    QString txProblem;
    if (m_transactions.activeForInstance(instanceId, nullptr, &txProblem)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentRepairRunner", "该实例已有活动事务。");
        return false;
    }

    m_beginTransactionId = AgentRepairTransactionStore::newId();
    m_beginWorkspaceId = AgentWorkspaceStore::newId();
    m_beginVersionId = AgentWorkspaceStore::newVersionId(m_beginWorkspaceId);
    m_beginSourceRoot = sourceRoot;
    m_beginWorkspaceRoot = m_workspaces.workspaceRoot(m_beginWorkspaceId);
    m_beginScopes = scopes;
    m_beginDone = done;
    m_cancel = std::make_shared<std::atomic_bool>(false);

    AgentWorkspaceRecord workspace;
    workspace.id = m_beginWorkspaceId;
    workspace.sourceInstanceId = instanceId;
    workspace.sessionId = budget.sessionId;
    workspace.versionId = m_beginVersionId;
    workspace.rootPath = m_beginWorkspaceRoot;
    workspace.status = QStringLiteral("copying");
    QString workspaceProblem;
    if (!m_workspaces.create(workspace, &workspaceProblem)) {
        if (problem != nullptr) *problem = workspaceProblem;
        return false;
    }
    AgentRepairTransactionRecord transaction;
    transaction.id = m_beginTransactionId;
    transaction.instanceId = instanceId;
    transaction.workspaceId = m_beginWorkspaceId;
    transaction.sessionId = budget.sessionId;
    transaction.sessionTitle = budget.sessionTitle;
    transaction.state = QStringLiteral("preparing");
    transaction.scopes = scopes;
    QString transactionProblem;
    if (!m_transactions.create(transaction, &transactionProblem)) {
        m_workspaces.remove(m_beginWorkspaceId, true, nullptr);
        if (problem != nullptr) *problem = transactionProblem;
        return false;
    }

    m_active = true;
    VersionManager *versions = m_owner->m_versionManager;
    const QString source = sourceRoot;
    const QString workspaceRoot = m_beginWorkspaceRoot;
    const QString versionId = m_beginVersionId;
    const std::shared_ptr<std::atomic_bool> cancel = m_cancel;
    m_beginWatcher = new QFutureWatcher<BeginPrepared>(this);
    connect(m_beginWatcher, &QFutureWatcher<BeginPrepared>::finished, this, [this, cancel] {
        QFutureWatcher<BeginPrepared> *watcher = m_beginWatcher;
        m_beginWatcher = nullptr;
        const BeginPrepared prepared = watcher->result();
        watcher->deleteLater();
        if (!m_active) return;

        AgentRepairTransactionRecord record;
        QString loadProblem;
        if (!m_transactions.load(m_beginTransactionId, &record, &loadProblem)) {
            m_active = false;
            if (m_beginDone) {
                AgentRepairBeginResult failed;
                failed.ok = false;
                failed.problem = loadProblem;
                failed.errorCode = QStringLiteral("integrity_failure");
                m_beginDone(failed);
            }
            return;
        }
        if (!prepared.ok || cancel->load()) {
            // 准备工作区就失败：事务记 cancelled（不占实例），工作区连登记一起删。
            // 以前记 failed，而 failed 算活动事务，下一次 repair.begin 得先去回滚它。
            record.state = QStringLiteral("cancelled");
            record.problem = prepared.problem;
            record.scopeBytes = prepared.scopeBytes;
            record.budgetBytes = prepared.budgetBytes;
            record.grantedBy = prepared.grantedBy;
            m_transactions.save(record, nullptr);
            m_workspaces.remove(m_beginWorkspaceId, true, nullptr);
            m_active = false;
            const AgentRepairHost::BeginCompletion callback = m_beginDone;
            m_beginDone = {};
            if (callback) {
                AgentRepairBeginResult result;
                result.ok = false;
                result.transactionId = record.id;
                result.workspaceId = record.workspaceId;
                result.problem = prepared.problem;
                result.errorCode = prepared.errorCode.isEmpty()
                                       ? QStringLiteral("integrity_failure")
                                       : prepared.errorCode;
                result.scopeBytes = prepared.scopeBytes;
                result.budgetBytes = prepared.budgetBytes;
                result.grantedBy = prepared.grantedBy;
                callback(result);
            }
            return;
        }
        record.baseline = prepared.baseline;
        record.budgetBytes = prepared.budgetBytes;
        record.scopeBytes = prepared.scopeBytes;
        record.grantedBy = prepared.grantedBy;
        record.state = QStringLiteral("ready");
        record.problem.clear();
        m_transactions.save(record, nullptr);
        m_workspaces.updateStatus(m_beginWorkspaceId, QStringLiteral("ready"), nullptr);
        m_active = false;
        const AgentRepairHost::BeginCompletion callback = m_beginDone;
        m_beginDone = {};
        if (callback) {
            AgentRepairBeginResult result;
            result.ok = true;
            result.transactionId = record.id;
            result.workspaceId = record.workspaceId;
            result.baselineBytes = prepared.bytes;
            result.scopeBytes = prepared.scopeBytes;
            result.budgetBytes = prepared.budgetBytes;
            result.grantedBy = prepared.grantedBy;
            callback(result);
        }
    });
    m_beginWatcher->setFuture(QtConcurrent::run([=] {
        BeginPrepared prepared;
        // 预算先判：范围大小只 stat 不哈希，超限就不必去复制整个实例。
        QString measureProblem;
        qint64 scopeBytes = 0;
        if (!AgentRepairTransactionStore::measureScope(source, scopes, &scopeBytes,
                                                      &measureProblem)) {
            prepared.problem = measureProblem;
            prepared.errorCode = QStringLiteral("integrity_failure");
            return prepared;
        }
        prepared.scopeBytes = scopeBytes;
        const AgentRepairBudget::Decision decision =
            AgentRepairBudget::decide(scopeBytes, budget.requestedMb);
        prepared.budgetBytes = decision.grantBytes;
        prepared.grantedBy = decision.grantedBy;
        if (!decision.ok) {
            prepared.problem = decision.problem;
            prepared.errorCode = decision.errorCode;
            return prepared;
        }
        if (decision.needsUserConfirm && !budget.userConfirmed) {
            prepared.problem = QCoreApplication::translate("AgentRepairRunner", "本次事务预算 %1 MB 超过自动上限 %2 MB，需要用户确认。")
                                   .arg(decision.grantBytes / (1024 * 1024))
                                   .arg(AgentRepairBudget::kAutoCeilingBytes / (1024 * 1024));
            prepared.errorCode = QStringLiteral("budget_exceeded");
            return prepared;
        }
        qint64 bytes = 0;
        QDirIterator it(source, QDir::Files | QDir::Hidden | QDir::System,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            bytes += it.fileInfo().size();
            if (bytes > kTransactionLimitBytes) break;
        }
        if (bytes > kTransactionLimitBytes) {
            // 整实例的硬红线：预算批的是范围，这条线不跟着预算走，只能换一条路。
            prepared.problem = QCoreApplication::translate("AgentRepairRunner", "实例超过 16 GB 事务上限。");
            prepared.errorCode = QStringLiteral("unsupported_operation");
            return prepared;
        }
        const QStorageInfo storage(workspaceRoot);
        if (storage.isValid() && storage.bytesAvailable() < bytes + kTransactionHeadroomBytes) {
            prepared.problem = QCoreApplication::translate("AgentRepairRunner", "事务工作区所在磁盘空间不足。");
            prepared.errorCode = QStringLiteral("insufficient_space");
            return prepared;
        }
        QString copyProblem;
        if (!versions->copyInstanceFrom(source, QFileInfo(source).fileName(), workspaceRoot,
                                        versionId, &copyProblem)) {
            prepared.problem = copyProblem;
            return prepared;

        }
        // 播种进来的旧日志与崩溃报告不属于本次事务：清掉之后，验证那一趟只认本次运行。
        // 这些路径不在事务范围里，不会进差异。
        AgentWorkspaceSeed::pruneRuntimeNoise(workspaceRoot + QStringLiteral("/versions/") +
                                              versionId);
        if (cancel->load()) {
            prepared.problem = QCoreApplication::translate("AgentRepairRunner", "事务创建已取消。");
            return prepared;
        }
        QString baselineProblem;
        qint64 capturedBytes = 0;
        prepared.baseline = AgentRepairTransactionStore::captureBaseline(
            source, scopes, &baselineProblem, decision.grantBytes, &capturedBytes);
        if (!baselineProblem.isEmpty()) {
            prepared.problem = baselineProblem;
            prepared.scopeBytes = capturedBytes;
            // 量完之后范围又变大、超过这次批到的预算：那是预算问题，不是现场不可信。
            prepared.errorCode = capturedBytes > decision.grantBytes
                                     ? QStringLiteral("budget_exceeded")
                                     : QStringLiteral("integrity_failure");
            return prepared;
        }
        prepared.scopeBytes = capturedBytes;
        prepared.bytes = bytes;
        prepared.ok = true;
        return prepared;
    }));
    return true;
}

void AgentRepairRunner::cancelBegin() {
    // 只撤 begin 那一趟：提交（`finish(commit=true)`）写的是原实例，不吃这个取消位。
    if (m_beginWatcher == nullptr || !m_cancel) return;
    m_cancel->store(true);
}

bool AgentRepairRunner::measureScopeBytes(const QString &instanceId, const QStringList &scopes,
                                         qint64 *scopeBytes, QString *problem) {
    if (scopeBytes != nullptr) *scopeBytes = 0;
    if (instanceId.isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentRepairRunner", "实例未接入。");
        return false;
    }
    const QString sourceRoot = AppPaths::versionDir(instanceId);
    if (!QDir(sourceRoot).exists()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentRepairRunner", "实例目录不存在。");
        return false;
    }
    return AgentRepairTransactionStore::measureScope(sourceRoot, scopes, scopeBytes, problem);
}

bool AgentRepairRunner::finish(const QString &transactionId, bool commit,
                               const AgentRepairHost::FinishCompletion &done, QString *problem) {
    if (m_active || m_beginWatcher != nullptr || m_finishWatcher != nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentRepairRunner", "已有事务操作在运行。");
        return false;
    }
    AgentRepairTransactionRecord record;
    QString txProblem;
    if (!m_transactions.load(transactionId, &record, &txProblem)) {
        if (problem != nullptr) *problem = txProblem;
        return false;
    }
    if (!record.active()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentRepairRunner", "事务已经结束。");
        return false;
    }
    if (commit && !record.verification.value(QStringLiteral("ok")).toBool() &&
        !record.verification.value(QStringLiteral("allowNonFatalCommit")).toBool()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentRepairRunner", "事务尚未通过验证，无法提交。");
        return false;
    }
    m_finishTransactionId = transactionId;
    m_finishCommit = commit;
    m_finishDone = done;
    m_active = true;

    if (!commit) {
        QString restoreProblem;
        QSet<QString> changed;
        AgentWorkspaceRecord workspace;
        const QString sourceRoot = AppPaths::versionDir(record.instanceId);
        // 提交过的事务把原文件备份在启动器备份目录（record.backupPath）；没有这个字段的
        // 旧事务照旧读事务目录里的那一份。
        const QString legacyBackupRoot = AgentPaths::transactionsDir() + QLatin1Char('/') +
                                         record.id + QStringLiteral("/backups");
        const QString backupRoot = record.backupPath.isEmpty()
                                       ? legacyBackupRoot
                                       : record.backupPath + QStringLiteral("/files");
        // 未提交且无原件备份的事务从未改过原实例的文件与设置，回滚只需关闭事务，
        // 不回放文件、不回写设置，更不能拿工作区里的新增项去删除原实例同名文件。
        const bool hasLegacyBackup =
            record.backupPath.isEmpty() && QDir(legacyBackupRoot).exists();
        const bool hasBackup = !record.backupPath.isEmpty() || hasLegacyBackup;
        const bool uncommitted = record.isUncommitted(hasLegacyBackup);
        if (!uncommitted && hasBackup) {
            if (m_workspaces.load(record.workspaceId, &workspace, &restoreProblem)) {
                const QString workspaceVersion = workspace.rootPath +
                                                 QStringLiteral("/versions/") +
                                                 workspace.versionId;
                QString diffProblem;
                const QList<AgentRepairFileChange> changes = AgentRepairTransactionStore::diff(
                    workspaceVersion, record.baseline, record.scopes, &diffProblem);
                if (!diffProblem.isEmpty()) {
                    restoreProblem = diffProblem;
                } else {
                    for (const auto &change : changes) {
                        if (!safeRelative(change.relativePath)) continue;
                        const QString sourcePath =
                            sourceRoot + QLatin1Char('/') + change.relativePath;
                        const QString backupPath =
                            backupRoot + QLatin1Char('/') + change.relativePath;
                        if (QFileInfo(backupPath).isFile()) {
                            if (!copyFile(backupPath, sourcePath)) {
                                restoreProblem = QCoreApplication::translate("AgentRepairRunner", "回滚文件失败：%1")
                                                     .arg(change.relativePath);
                                break;
                            }
                            changed.insert(change.relativePath);
                        } else if (change.kind == AgentRepairFileChange::Kind::Added) {
                            QFile::remove(sourcePath);
                            changed.insert(change.relativePath);
                        }
                    }
                }
            } else {
                restoreProblem = QCoreApplication::translate("AgentRepairRunner", "找不到事务工作区登记。");
            }
        }
        if (!uncommitted) {
            for (auto it = record.settings.begin(); it != record.settings.end(); ++it) {
                const QJsonObject entry = it.value().toObject();
                if (entry.contains(QStringLiteral("old")) && m_applySetting) {
                    m_applySetting(it.key(), entry.value(QStringLiteral("old")), nullptr);
                }
            }
        }
        record.state = restoreProblem.isEmpty() ? QStringLiteral("rolled_back")
                                                : QStringLiteral("failed");
        record.problem = restoreProblem;
        QString saveProblem;
        if (m_transactions.save(record, &saveProblem)) {
            m_workspaces.updateStatus(record.workspaceId, record.state, nullptr);
        } else if (restoreProblem.isEmpty()) {
            restoreProblem = saveProblem;
        }
        m_active = false;
        QTimer::singleShot(0, this, [this, record, restoreProblem, changed] {
            const AgentRepairHost::FinishCompletion callback = m_finishDone;
            m_finishDone = {};
            if (callback) {
                AgentRepairFinishResult result;
                result.ok = restoreProblem.isEmpty();
                result.committed = false;
                result.transactionId = record.id;
                for (const QString &path : changed) result.changedFiles.append(path);
                result.problem = restoreProblem;
                callback(result);
            }
        });
        return true;
    }

    m_transactions.updateState(record.id, QStringLiteral("committing"), QString(), nullptr);
    QList<QPair<QString, QJsonValue>> appliedSettings;
    // 提交路径的失败出口只有一个形状：把已经应用的设置写回旧值、事务置 failed、返回 false。
    // 以前「已被外部修改」那支漏了回滚，前面几条设置就留在盘上了；`*problem` 在调用方
    // 传 nullptr 时还会空指针。收进这里，一处管住。
    const auto failCommit = [&](const QString &reason) {
        for (const auto &applied : appliedSettings) {
            m_applySetting(applied.first, applied.second, nullptr);
        }
        if (problem != nullptr) *problem = reason;
        m_transactions.updateState(record.id, QStringLiteral("failed"), reason, nullptr);
        m_active = false;
        return false;
    };
    for (auto it = record.settings.begin(); it != record.settings.end(); ++it) {
        const QJsonObject entry = it.value().toObject();
        if (!entry.contains(QStringLiteral("old")) || !entry.contains(QStringLiteral("new"))) {
            // 记录不完整的设置没法回放：以前直接跳过、事务照样报提交成功，设置却没落盘。
            return failCommit(
                QCoreApplication::translate("AgentRepairRunner", "设置 %1 的事务记录不完整，无法提交。").arg(it.key()));
        }
        const QJsonValue oldValue = entry.value(QStringLiteral("old"));
        const QJsonValue newValue = entry.value(QStringLiteral("new"));
        if (m_readSetting && m_readSetting(it.key()) != oldValue) {
            return failCommit(
                QCoreApplication::translate("AgentRepairRunner", "设置 %1 已被外部修改。").arg(it.key()));
        }
        QString applyProblem;
        if (!m_applySetting || !m_applySetting(it.key(), newValue, &applyProblem)) {
            return failCommit(applyProblem.isEmpty() ? QCoreApplication::translate("AgentRepairRunner", "设置提交失败。")
                                                     : applyProblem);
        }
        appliedSettings.append({it.key(), oldValue});
    }

    AgentWorkspaceRecord workspace;
    if (!m_workspaces.load(record.workspaceId, &workspace, &txProblem)) {
        return failCommit(txProblem);
    }
    const QString sourceRoot = AppPaths::versionDir(record.instanceId);
    const QString workspaceVersion = workspace.rootPath + QStringLiteral("/versions/") +
                                     workspace.versionId;

    m_finishWatcher = new QFutureWatcher<FinishPrepared>(this);
    connect(m_finishWatcher, &QFutureWatcher<FinishPrepared>::finished, this,
            [this, record, appliedSettings] {
                QFutureWatcher<FinishPrepared> *watcher = m_finishWatcher;
                m_finishWatcher = nullptr;
                const FinishPrepared prepared = watcher->result();
                watcher->deleteLater();
                if (!m_active) return;
                if (prepared.ok) {
                    AgentRepairTransactionRecord updated;
                    if (m_transactions.load(record.id, &updated, nullptr)) {
                        updated.state = QStringLiteral("committed");
                        updated.problem.clear();
                        m_transactions.save(updated, nullptr);
                    }
                    m_workspaces.updateStatus(record.workspaceId, QStringLiteral("committed"),
                                              nullptr);
                } else {
                    for (const auto &applied : appliedSettings) {
                        if (m_applySetting) m_applySetting(applied.first, applied.second, nullptr);
                    }
                    // 回滚失败时那份备份要留着给玩家还原；回滚成功时已经删掉了，记录里别再指它。
                    AgentRepairTransactionRecord updated;
                    if (m_transactions.load(record.id, &updated, nullptr)) {
                        updated.state = QStringLiteral("rolled_back");
                        updated.problem = prepared.problem;
                        if (prepared.backupRemoved) updated.backupPath.clear();
                        m_transactions.save(updated, nullptr);
                    } else {
                        m_transactions.updateState(record.id, QStringLiteral("rolled_back"),
                                                   prepared.problem, nullptr);
                    }
                }
                m_active = false;
                const AgentRepairHost::FinishCompletion callback = m_finishDone;
                m_finishDone = {};
                if (callback) {
                    AgentRepairFinishResult result;
                    result.ok = prepared.ok;
                    result.committed = prepared.ok;
                    result.transactionId = record.id;
                    result.changedFiles = prepared.changed;
                    if (!prepared.backupId.isEmpty()) result.backupIds.append(prepared.backupId);
                    result.problem = prepared.problem;
                    callback(result);
                }
            });
    // 提交这一趟要在后台把「备份位置」写回事务记录（`m_transactions`），所以显式带上 this。
    m_finishWatcher->setFuture(QtConcurrent::run([=, this] {
        FinishPrepared prepared;
        QString diffProblem;
        const QList<AgentRepairFileChange> changes = AgentRepairTransactionStore::diff(
            workspaceVersion, record.baseline, record.scopes, &diffProblem);
        if (!diffProblem.isEmpty()) {
            prepared.problem = diffProblem;
            return prepared;
        }
        if (changes.size() > 2000) {
            prepared.problem = QCoreApplication::translate("AgentRepairRunner", "事务差异超过 2000 个文件。");
            return prepared;
        }
        // 空差异、也没改设置的提交是成功的空操作：不写备份（没东西可备），backupId 为空。
        if (changes.isEmpty() && record.settings.isEmpty()) {
            prepared.ok = true;
            return prepared;
        }
        // ① 核基线：被修改或删除的原文件要备份；新增的只记路径。
        QStringList backupPaths;
        QHash<QString, QString> expectedSha;
        for (const AgentRepairFileChange &change : changes) {
            if (!safeRelative(change.relativePath)) {
                prepared.problem = QCoreApplication::translate("AgentRepairRunner", "事务差异中包含不安全的路径。");
                return prepared;
            }
            if (change.kind == AgentRepairFileChange::Kind::Added) continue;
            const QString sourcePath = sourceRoot + QLatin1Char('/') + change.relativePath;
            QString fileSha256;
            QString fileSha1;
            if (!QFileInfo(sourcePath).isFile() ||
                !fileHashes(sourcePath, &fileSha256, &fileSha1) ||
                fileSha256 != change.beforeSha256) {
                prepared.problem = QCoreApplication::translate("AgentRepairRunner", "源文件在提交前被修改：%1")
                                       .arg(change.relativePath);
                return prepared;
            }
            backupPaths.append(change.relativePath);
            expectedSha.insert(change.relativePath, fileSha1);
        }
        // ② 写成一份启动器 Files 备份并发布；发布成功之前不碰原实例。
        BackupFiles::Manifest manifest;
        manifest.kind = BackupFiles::Kind::Files;
        manifest.root = QStringLiteral("files");
        manifest.label = record.instanceId;
        manifest.sourceInstanceId = record.instanceId;
        manifest.createdAt = QDateTime::currentDateTime();
        manifest.trigger = QString::fromLatin1("repair.commit");
        manifest.transactionId = record.id;
        manifest.sessionId = record.sessionId;
        manifest.sessionTitle = record.sessionTitle;
        for (const AgentRepairFileChange &change : changes) {
            if (change.kind != AgentRepairFileChange::Kind::Added) continue;
            manifest.added.append(change.relativePath);
            // 新增的这份内容在**工作区**里（提交后原样落到实例），现在就把 sha1 记下来：
            // 还原时只删内容没变的，玩家修完又改过的留着。读不动的那条不记 —— 还原按旧备份
            // 处理、照旧删掉，不会因为算不出 hash 就拦住整次提交。
            const QString sha1 = BackupFiles::sha1OfFile(
                workspaceVersion + QLatin1Char('/') + change.relativePath);
            if (!sha1.isEmpty()) manifest.addedHashes.insert(change.relativePath, sha1);
        }
        for (auto it = record.settings.begin(); it != record.settings.end(); ++it) {
            const QJsonObject entry = it.value().toObject();
            if (!entry.contains(QStringLiteral("old")) ||
                !entry.contains(QStringLiteral("new"))) {
                continue;
            }
            manifest.settings.append(QJsonObject{
                {QStringLiteral("key"), it.key()},
                {QStringLiteral("old"), entry.value(QStringLiteral("old"))},
                {QStringLiteral("new"), entry.value(QStringLiteral("new"))}});
        }
        const QString filesRoot = BackupFiles::backupDir(BackupFiles::Kind::Files);
        QDir().mkpath(filesRoot);
        // 提交时的备份上限跟着这次事务批到的预算走：范围能批多大，被覆盖的原文件就能备多大。
        // 旧事务记录里没有预算字段，按 512 MB 兜底。
        const qint64 backupBudget = qMax(BackupFiles::kMaxFilesBackupBytes, record.budgetBytes);
        const QString backupId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QString backupDir = QDir(filesRoot).filePath(backupId);
        const BackupFiles::WriteResult written = BackupFiles::writeFilesBackupFromDisk(
            manifest, sourceRoot, backupPaths, backupDir, {}, false, backupBudget);
        if (!written.ok) {
            // 备份不成立就整次不提交：宁可不修，也不做半份备份、不动原实例。
            prepared.problem = written.tooLarge
                ? QCoreApplication::translate("AgentRepairRunner", "本次修复要替换的原文件超过 %1 MB，未应用修复。")
                      .arg(backupBudget / (1024 * 1024))
                : written.noSpace
                      ? QCoreApplication::translate("AgentRepairRunner", "磁盘空间不足，无法在修复前备份原文件，未应用修复。")
                      : written.problem;
            return prepared;
        }
        for (const BackupFiles::FileRecord &file : written.manifest.files) {
            if (expectedSha.value(file.path) != file.sha1) {
                QDir(backupDir).removeRecursively();
                prepared.problem = QCoreApplication::translate("AgentRepairRunner", "源文件在提交前被修改：%1")
                                       .arg(file.path);
                return prepared;
            }
        }
        // ③ 把备份位置记进事务记录并落盘，再开始重放差异。
        AgentRepairTransactionRecord stamped = record;
        stamped.backupPath = backupDir;
        if (!m_transactions.save(stamped, nullptr)) {
            QDir(backupDir).removeRecursively();
            prepared.problem =
                QCoreApplication::translate("AgentRepairRunner", "无法记录修复前备份的位置，未应用修复。");
            return prepared;
        }
        const QString backupFileRoot = backupDir + QStringLiteral("/files");
        QList<AgentRepairFileChange> applied;
        for (const AgentRepairFileChange &change : changes) {
            const QString sourcePath = sourceRoot + QLatin1Char('/') + change.relativePath;
            const QString workspacePath = workspaceVersion + QLatin1Char('/') + change.relativePath;
            applied.append(change);
            if (change.kind == AgentRepairFileChange::Kind::Deleted) {
                if (!QFile::remove(sourcePath)) {
                    prepared.problem = QCoreApplication::translate("AgentRepairRunner", "删除源文件失败：%1")
                                           .arg(change.relativePath);
                    break;
                }
            } else {
                if (!QFileInfo(workspacePath).isFile()) {
                    prepared.problem = QCoreApplication::translate("AgentRepairRunner", "工作区文件不存在：%1")
                                           .arg(change.relativePath);
                    break;
                }
                QFile source(workspacePath);
                if (!source.open(QIODevice::ReadOnly)) {
                    prepared.problem = QCoreApplication::translate("AgentRepairRunner", "读取工作区文件失败：%1")
                                           .arg(change.relativePath);
                    break;
                }
                // 新增的文件可能落在源实例还不存在的子目录里（config/newmod/foo.toml）：
                // 不先建目录，QSaveFile 打不开，整批修复就回滚了。
                QDir().mkpath(QFileInfo(sourcePath).absolutePath());
                QSaveFile target(sourcePath);
                if (!target.open(QIODevice::WriteOnly)) {
                    prepared.problem = QCoreApplication::translate("AgentRepairRunner", "写入源文件失败：%1")
                                           .arg(change.relativePath);
                    break;
                }
                // 流式复制并同步算哈希：事务上限 16 GB，把每个改动文件整份读进内存会炸；
                // 0 字节的文件也走完这条路（`write(QByteArray())` 返回 0，不等于失败）。
                // 对不上就 cancelWriting()：暂存文件不落盘，源实例一个字节都不动。
                QCryptographicHash hash(QCryptographicHash::Sha256);
                bool writeOk = true;
                while (true) {
                    const QByteArray chunk = source.read(1024 * 1024);
                    if (chunk.isEmpty()) break;
                    hash.addData(chunk);
                    if (target.write(chunk) != chunk.size()) {
                        writeOk = false;
                        break;
                    }
                }
                if (source.error() != QFileDevice::NoError) {
                    target.cancelWriting();
                    prepared.problem = QCoreApplication::translate("AgentRepairRunner", "读取工作区文件失败：%1")
                                           .arg(change.relativePath);
                    break;
                }
                if (!writeOk) {
                    target.cancelWriting();
                    prepared.problem = QCoreApplication::translate("AgentRepairRunner", "写入源文件失败：%1")
                                           .arg(change.relativePath);
                    break;
                }
                if (QString::fromLatin1(hash.result().toHex()) != change.afterSha256) {
                    target.cancelWriting();
                    prepared.problem = QCoreApplication::translate("AgentRepairRunner", "工作区文件在提交前变化：%1")
                                           .arg(change.relativePath);
                    break;
                }
                if (!target.commit()) {
                    prepared.problem = QCoreApplication::translate("AgentRepairRunner", "写入源文件失败：%1")
                                           .arg(change.relativePath);
                    break;
                }
                if (sha256Of(sourcePath) != change.afterSha256) {
                    prepared.problem = QCoreApplication::translate("AgentRepairRunner", "提交后哈希不匹配：%1")
                                           .arg(change.relativePath);
                    break;
                }
            }
            prepared.changed.append(change.relativePath);
        }
        if (!prepared.problem.isEmpty()) {
            // ④ 回滚：成功就删掉这份备份，失败就保留并给出 backupId 和还原位置。
            bool rolled = true;
            for (int i = applied.size() - 1; i >= 0; --i) {
                const AgentRepairFileChange &change = applied.at(i);
                const QString sourcePath = sourceRoot + QLatin1Char('/') + change.relativePath;
                if (change.kind == AgentRepairFileChange::Kind::Added) {
                    rolled = (!QFileInfo::exists(sourcePath) || QFile::remove(sourcePath)) && rolled;
                } else {
                    rolled = copyFile(backupFileRoot + QLatin1Char('/') + change.relativePath,
                                      sourcePath) &&
                             rolled;
                }
            }
            prepared.changed.clear();
            if (rolled) {
                QDir(backupDir).removeRecursively();
                prepared.backupRemoved = true;
            } else {
                prepared.backupId = backupId;
                prepared.problem +=
                    QCoreApplication::translate("AgentRepairRunner", "修复未能完成，部分文件未能回滚；修复前的原文件备份已保留，可在实例设置「备份与操作」页的「从快照恢复…」中还原。");
            }
            return prepared;
        }
        // ⑤ 成功：保留备份，按实例执行保留策略。
        prepared.ok = true;
        prepared.committed = true;
        prepared.backupId = backupId;
        BackupFiles::pruneFilesBackups(record.instanceId, record.sessionId);
        return prepared;
    }));
    return true;
}
