/**
 * @file AgentLauncherToolsWrites.cpp
 * @brief `AgentLauncherTools` 的写工具与审批执行（见 .hpp）。
 *
 * 设置写、模组启停、备份创建与恢复先出审批卡；用户确认后在这里落盘。
 * 加载器的安装/切换/回滚也在这张审批表里，具体落盘实现见 `AgentLauncherToolsLoader.cpp`。
 */

#include "AgentLauncherTools.hpp"

#include "../manage/BackupFiles.hpp"
#include "../manage/InstanceFiles.hpp"
#include "AgentApprovalPolicy.hpp"
#include "AgentLauncherToolsInternals.hpp"
#include "AgentLoaderInstall.hpp"
#include "AgentLoaderTransaction.hpp"
#include "AgentRepairTransaction.hpp"
#include "AgentWorkspaceStore.hpp"
#include "util/AppPaths.hpp"
#include "util/Elevation.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

using namespace AgentLauncherToolsInternals;

namespace {

AgentApprovalPolicy::Context policyContext(const AgentToolContext &context, bool strictEgress) {
    AgentApprovalPolicy::Context policy;
    policy.sessionId = context.sessionId;
    policy.instanceId = context.instanceId;
    policy.strictEgress = strictEgress;
    policy.permissionMode = context.permissionMode;
    policy.checkPreconditions = false;
    return policy;
}

}  // namespace

AgentToolResult AgentLauncherTools::handleSettingsSet(const Agent::ToolCall &call,
                                                      const AgentToolContext &context) {
    const QString key = call.arguments.value(QStringLiteral("key")).toString();
    const QString raw = call.arguments.value(QStringLiteral("value")).toString();
    if (!settingsKeys().contains(key)) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "该设置键不在白名单中。"),
                           QStringLiteral("invalid_arguments"));
    }
    AgentHostSettings settings;
    QString problem;
    if (!m_host->settings(&settings, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("missing_required_context"));
    }
    const QJsonValue oldValue = settings.values.value(key);
    // 事务里的设置写入在提交时要按 `old` 回放：连当前值都读不到就没有旧值可记，
    // 记录里只剩 `new`、提交时被跳过，用户在审批卡上白点一次。这种情况当场拒。
    const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
    if (!workspaceId.isEmpty() && oldValue.isUndefined()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "无法读取该设置的当前值，不能在修复事务中修改：%1")
                               .arg(key),
                           QStringLiteral("unsupported_operation"));
    }
    // 值统一按字符串传，类型按当前值（或已知键）决定：布尔/整数/枚举各一档。
    QJsonValue parsed = raw;
    const bool booleanKey = key == QStringLiteral("memory.auto") ||
                            key == QStringLiteral("java.autoSelect") ||
                            key == QStringLiteral("launch.showGameLog");
    if (booleanKey) {
        const QString lowered = raw.trimmed().toLower();
        if (lowered != QStringLiteral("true") && lowered != QStringLiteral("false")) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentLauncherTools", "该设置键只接受 true 或 false。"),
                               QStringLiteral("invalid_arguments"));
        }
        parsed = lowered == QStringLiteral("true");
    } else if (key == QStringLiteral("memory.xmx") || key == QStringLiteral("memory.xms")) {
        bool ok = false;
        const int number = raw.toInt(&ok);
        if (!ok || number < (key == QStringLiteral("memory.xmx") ? 512 : 256) || number > 65536) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentLauncherTools", "内存取值超出范围（Xmx 512–65536 MB，Xms 256–65536 MB）。"),
                               QStringLiteral("invalid_arguments"));
        }
        parsed = number;
    }
    QString transactionId;
    if (!workspaceId.isEmpty()) {
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        if (!transactions.loadByWorkspace(workspaceId, &record, &problem) ||
            record.instanceId != context.instanceId) {
            return errorResult(Agent::ErrorKind::ToolError,
                               problem.isEmpty() ? QCoreApplication::translate("AgentLauncherTools", "该工作区没有对应的修复事务。") : problem,
                               QStringLiteral("not_found"));
        }
        transactionId = record.id;
    } else if (!context.instanceId.isEmpty()) {
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord active;
        if (transactions.activeForInstance(context.instanceId, &active, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentLauncherTools", "修复事务进行中，不能直接修改启动器设置。请带 workspaceId 调用。"),
                               QStringLiteral("transaction_conflict"));
        }
    }
    Pending pending;
    pending.kind = Pending::Kind::SettingsWrite;
    pending.call = call;
    pending.context = context;
    pending.key = key;
    pending.value = parsed;
    pending.oldValue = oldValue;
    pending.workspaceId = workspaceId;
    pending.transactionId = transactionId;
    pending.egress = writeEgress();
    const QString summary = QCoreApplication::translate("AgentLauncherTools", "修改设置 %1：%2 → %3")
                                .arg(key, oldValue.toVariant().toString(), raw);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        // 写工具的审批闸拒绝只可能是策略性拒绝（Auto-safe 范围外、事务内直写原实例…）。
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }
    return approvalRequired(pending, QCoreApplication::translate("AgentLauncherTools", "修改启动器设置"), summary, summary, QString(),
                            QCoreApplication::translate("AgentLauncherTools", "只修改白名单中的设置键；写入失败不会覆盖已保存的设置。"), pending.egress);
}

AgentToolResult AgentLauncherTools::handleModsSetEnabled(const Agent::ToolCall &call,
                                                         const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString fileName = call.arguments.value(QStringLiteral("fileName")).toString();
    const bool enable = call.arguments.value(QStringLiteral("enabled")).toBool();
    QString problem = InstanceFiles::validateFileName(fileName);
    if (!problem.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("invalid_arguments"));
    }
    if (!fileName.endsWith(QStringLiteral(".jar")) &&
        !fileName.endsWith(QStringLiteral(".jar.disabled"))) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "只能处理 .jar 和 .jar.disabled 文件。"),
                           QStringLiteral("invalid_arguments"));
    }
    const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
    // 已经是目标状态：直接回成功 + noop。重复启用/禁用不是故障，不应该让模型
    // 把它当成“没改成功”去换一种写法重试。
    const auto alreadyDone = [&]() {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = enable
                             ? QCoreApplication::translate("AgentLauncherTools", "该模组已处于启用状态：%1")
                                   .arg(fileName)
                             : QCoreApplication::translate("AgentLauncherTools", "该模组已处于禁用状态：%1")
                                   .arg(fileName);
        result.data = QJsonObject{{QStringLiteral("fileName"), fileName},
                                  {QStringLiteral("enabled"), enable},
                                  {QStringLiteral("previous"), fileName},
                                  {QStringLiteral("noop"), true},
                                  {QStringLiteral("egress"), writeEgress()}};
        return result;
    };
    if (!workspaceId.isEmpty()) {
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        if (!workspaces.load(workspaceId, &workspace, &problem) ||
            workspace.sourceInstanceId != context.instanceId) {
            return errorResult(Agent::ErrorKind::ToolError,
                               problem.isEmpty() ? QCoreApplication::translate("AgentLauncherTools", "工作区与当前实例不匹配。") : problem,
                               QStringLiteral("not_found"));
        }
        // 工作区必须属于一个**还在活动**的事务：`repair.begin` 之后的工作区才允许改。
        // 旧计划里的 `$from` 引用会指到早已回滚的那一份，那时同名文件可能已经是
        // `.disabled`，报出来的是一条指向文件名的 not_found，模型永远纠正不了（#295）。
        {
            AgentRepairTransactionStore transactions;
            AgentRepairTransactionRecord record;
            if (!transactions.loadByWorkspace(workspaceId, &record, nullptr) || !record.active()) {
                return errorResult(
                    Agent::ErrorKind::ToolError,
                    QCoreApplication::translate("AgentLauncherTools",
                                                "该工作区不属于活动事务（事务 %1，状态 %2），无法继续修改。"
                                                "请先调用 repair.begin，再使用新的 workspaceId 调用。")
                        .arg(record.id.isEmpty() ? QCoreApplication::translate(
                                                       "AgentLauncherTools", "未登记")
                                                 : record.id,
                             record.state.isEmpty() ? QCoreApplication::translate(
                                                          "AgentLauncherTools", "未知")
                                                    : record.state),
                    QStringLiteral("transaction_conflict"));
            }
        }
        const QString path = workspace.rootPath + QStringLiteral("/versions/") +
                             workspace.versionId + QStringLiteral("/mods/") + fileName;
        if (!QFileInfo(path).isFile()) {
            return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "工作区的 mods 目录中没有该文件。"),
                               QStringLiteral("not_found"));
        }
        if (fileName.endsWith(QStringLiteral(".jar")) == enable) return alreadyDone();
    } else {
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord active;
        if (transactions.activeForInstance(context.instanceId, &active, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentLauncherTools", "修复事务进行中，不能直接修改原实例。请带 workspaceId 调用。"),
                               QStringLiteral("transaction_conflict"));
        }
        QList<AgentHostModEntry> mods;
        if (!m_host->mods(context.instanceId, &mods, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem,
                               QStringLiteral("not_found"));
        }
        bool found = false;
        bool alreadyMatches = false;
        for (const AgentHostModEntry &entry : mods) {
            if (entry.fileName == fileName) {
                found = true;
                alreadyMatches = entry.enabled == enable;
            }
        }
        if (!found) {
            return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "mods 目录中没有该文件。"),
                               QStringLiteral("not_found"));
        }
        if (alreadyMatches) return alreadyDone();
    }
    Pending pending;
    pending.kind = Pending::Kind::ModToggle;
    pending.call = call;
    pending.context = context;
    pending.fileName = fileName;
    pending.enable = enable;
    pending.workspaceId = workspaceId;
    pending.egress = writeEgress();
    const QString summary = (enable ? QCoreApplication::translate("AgentLauncherTools", "启用模组：%1")
                                 : QCoreApplication::translate("AgentLauncherTools", "禁用模组：%1"))
                                .arg(fileName);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }
    return approvalRequired(pending, QCoreApplication::translate("AgentLauncherTools", "启停模组"), summary, summary, QString(),
                            QCoreApplication::translate("AgentLauncherTools", "只修改扩展名（.jar ↔ .jar.disabled），可随时改回。"),
                            pending.egress);
}

AgentToolResult AgentLauncherTools::handleModsRemove(const Agent::ToolCall &call,
                                                     const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString fileName = call.arguments.value(QStringLiteral("fileName")).toString();
    const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
    QString problem = InstanceFiles::validateFileName(fileName);
    if (!problem.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("invalid_arguments"));
    }
    if (!fileName.endsWith(QStringLiteral(".jar")) &&
        !fileName.endsWith(QStringLiteral(".jar.disabled"))) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "只能处理 .jar 和 .jar.disabled 文件。"),
                           QStringLiteral("invalid_arguments"));
    }
    // 只删事务工作区里的副本：原实例一个字节都不动，删除进 repair.diff，
    // 提交时由事务先备份再删源文件，回滚就是丢弃工作区。
    if (workspaceId.isEmpty()) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentLauncherTools",
                                        "删除只作用于事务工作区：先 repair.begin，再带 workspaceId 调用。"),
            QStringLiteral("invalid_arguments"));
    }
    AgentWorkspaceStore workspaces;
    AgentWorkspaceRecord workspace;
    if (!workspaces.load(workspaceId, &workspace, &problem) ||
        workspace.sourceInstanceId != context.instanceId) {
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty()
                               ? QCoreApplication::translate("AgentLauncherTools", "工作区与当前实例不匹配。")
                               : problem,
                           QStringLiteral("not_found"));
    }
    {
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        if (!transactions.loadByWorkspace(workspaceId, &record, nullptr) || !record.active()) {
            return errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate("AgentLauncherTools",
                                            "该工作区不属于活动事务（事务 %1，状态 %2），无法继续修改。"
                                            "请先调用 repair.begin，再使用新的 workspaceId 调用。")
                    .arg(record.id.isEmpty()
                             ? QCoreApplication::translate("AgentLauncherTools", "未登记")
                             : record.id,
                         record.state.isEmpty()
                             ? QCoreApplication::translate("AgentLauncherTools", "未知")
                             : record.state),
                QStringLiteral("transaction_conflict"));
        }
    }
    const QString path = workspace.rootPath + QStringLiteral("/versions/") +
                         workspace.versionId + QStringLiteral("/mods/") + fileName;
    if (!QFileInfo(path).isFile()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "工作区的 mods 目录中没有该文件。"),
                           QStringLiteral("not_found"));
    }
    Pending pending;
    pending.kind = Pending::Kind::ModRemove;
    pending.call = call;
    pending.context = context;
    pending.fileName = fileName;
    pending.workspaceId = workspaceId;
    pending.egress = writeEgress();
    const QString summary =
        QCoreApplication::translate("AgentLauncherTools", "从工作区删除模组：%1").arg(fileName);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }
    return approvalRequired(
        pending, QCoreApplication::translate("AgentLauncherTools", "删除模组文件"), summary, summary,
        QString(),
        QCoreApplication::translate("AgentLauncherTools",
                                    "仅删除事务工作区中的副本；原实例在 repair.finish commit 之前不作改动，"
                                    "回滚即丢弃工作区。"),
        pending.egress);
}

AgentToolResult AgentLauncherTools::handleBackupCreate(const Agent::ToolCall &call,
                                                       const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    QStringList scopes;
    for (const QJsonValue &value : call.arguments.value(QStringLiteral("scopes")).toArray()) {
        const QString scope = value.toString();
        if (scope == QStringLiteral("config") || scope == QStringLiteral("mods") ||
            scope == QStringLiteral("options") || scope == QStringLiteral("servers")) {
            scopes.append(scope);
        }
    }
    if (scopes.isEmpty()) scopes = {QStringLiteral("config"), QStringLiteral("options")};
    const QString reason = call.arguments.value(QStringLiteral("reason")).toString();
    AgentHostBackupPlan plan;
    QString problem;
    if (!m_host->planBackup(context.instanceId, scopes, &plan, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    if (plan.relativePaths.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "所选范围内没有可备份的文件。"),
                           QStringLiteral("not_found"));
    }
    Pending pending;
    pending.kind = Pending::Kind::BackupCreate;
    pending.call = call;
    pending.context = context;
    pending.plan = plan;
    pending.reason = reason;
    pending.egress = writeEgress();
    QString preview = QCoreApplication::translate("AgentLauncherTools", "范围：%1\n文件：%2 个\n大小：%3 字节\n保存位置：%4\n")
                          .arg(plan.scope)
                          .arg(plan.relativePaths.size())
                          .arg(plan.bytes)
                          .arg(plan.saveLocation);
    // 确认卡最多列 50 个文件名，超出时末尾用总数带过；450 个文件会把卡片撑成一屏。
    constexpr int kPreviewFileLimit = 50;
    const int previewCount = qMin(int(plan.relativePaths.size()), kPreviewFileLimit);
    for (int i = 0; i < previewCount; ++i) {
        preview += QStringLiteral("  %1\n").arg(plan.relativePaths.at(i));
    }
    if (plan.relativePaths.size() > kPreviewFileLimit) {
        preview += QCoreApplication::translate("AgentLauncherTools", "…… 等 %1 个文件\n")
                       .arg(plan.relativePaths.size());
    }
    const QString summary = QCoreApplication::translate("AgentLauncherTools", "创建备份：%1（%2 个文件）")
                                .arg(plan.scope)
                                .arg(plan.relativePaths.size());
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }
    return approvalRequired(pending, QCoreApplication::translate("AgentLauncherTools", "创建维护备份"), summary, preview, QString(),
                            QCoreApplication::translate("AgentLauncherTools", "备份保存在启动器备份目录，删除会话不影响备份。"),
                            pending.egress);
}

AgentToolResult AgentLauncherTools::handleBackupRestore(const Agent::ToolCall &call,
                                                        const AgentToolContext &context) {
    {
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord active;
        QString problem;
        if (transactions.activeForInstance(context.instanceId, &active, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentLauncherTools", "修复事务进行中，不能直接恢复备份。请先提交或回滚事务。"),
                               QStringLiteral("transaction_conflict"));
        }
    }
    const QString backupId = call.arguments.value(QStringLiteral("backupId")).toString();
    QList<AgentHostBackupRef> backups;
    QString problem;
    if (!m_host->backups(&backups, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    bool found = false;
    AgentHostBackupRef target;
    for (const AgentHostBackupRef &backup : backups) {
        if (backup.backupId == backupId) {
            found = true;
            target = backup;
        }
    }
    if (!found) return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "找不到该备份。"),
                                   QStringLiteral("not_found"));
    if (!target.restorable) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "该备份由启动器管理，请在实例设置「备份与操作」页的「从快照恢复…」中还原。"),
                           QStringLiteral("unsupported_operation"));
    }
    // 只准写回会话锁定的实例（D8）：备份记的是别的实例就拒绝，不跟着元数据写过去。
    if (target.instanceId.isEmpty() || target.instanceId != context.instanceId) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "该备份不属于当前锁定的实例，已拒绝还原。"),
                           QStringLiteral("permission_denied"));
    }
    Pending pending;
    pending.kind = Pending::Kind::BackupRestore;
    pending.call = call;
    pending.context = context;
    pending.backup = target;
    pending.egress = writeEgress();
    // 同名备份可能有好几份，玩家靠时间认。
    const QString summary =
        target.createdAt.isValid()
            ? QCoreApplication::translate("AgentLauncherTools", "恢复备份：%1（%2）")
                  .arg(target.label,
                       target.createdAt.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm")))
            : QCoreApplication::translate("AgentLauncherTools", "恢复备份：%1").arg(target.label);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }
    return approvalRequired(pending, QCoreApplication::translate("AgentLauncherTools", "恢复备份"), summary, summary, QString(),
                            QCoreApplication::translate("AgentLauncherTools", "恢复前会先创建快照；来源会话已删除时也能恢复。"),
                            pending.egress);
}

// ---------------------------------------------------------------- 审批

AgentToolResult AgentLauncherTools::resolveApproval(const QString &approvalId, bool approved) {
    if (!m_pending.contains(approvalId)) {
        // 这张卡已经决定过或随取消一起作废：与当前待审批状态冲突。
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "审批请求已失效。"),
                           QStringLiteral("transaction_conflict"));
    }
    const Pending pending = m_pending.take(approvalId);
    if (!approved) {
        if (pending.kind == Pending::Kind::ResourceInstall && m_host != nullptr) {
            m_host->discardResourcePreview(pending.resourceToken);
        }
        AgentToolResult result = errorResult(
            Agent::ErrorKind::ApprovalDenied, QCoreApplication::translate("AgentLauncherTools", "用户已拒绝本次操作，未修改任何内容。"),
            QStringLiteral("permission_denied"));
        result.data = QJsonObject{{QStringLiteral("denied"), true}};
        return result;
    }
    switch (pending.kind) {
    case Pending::Kind::Generic:
        return autoResult(pending.data, pending.summary, pending.egress, false);
    case Pending::Kind::SettingsWrite: {
        QJsonObject applied;
        QString problem;
        if (!pending.workspaceId.isEmpty()) {
            AgentRepairTransactionStore transactions;
            if (!transactions.recordSetting(pending.transactionId, pending.key, pending.oldValue,
                                            pending.value, &problem)) {
                return errorResult(Agent::ErrorKind::ToolError, problem,
                                   QStringLiteral("transaction_conflict"));
            }
            applied = QJsonObject{{QStringLiteral("transaction"), true}};
        } else if (!m_host->applySetting(pending.key, pending.value, &applied, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem,
                               QStringLiteral("not_found"));
        }
        QJsonObject data{{QStringLiteral("key"), pending.key},
                         {QStringLiteral("oldValue"), pending.oldValue},
                         {QStringLiteral("newValue"), pending.value},
                         {QStringLiteral("applied"), applied},
                         {QStringLiteral("egress"), pending.egress}};
        const QString summary =
            QCoreApplication::translate("AgentLauncherTools", "已写入设置 %1（旧值 %2）。")
                .arg(pending.key, pending.oldValue.toVariant().toString());
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = summary;
        result.data = data;
        return result;
    }
    case Pending::Kind::ModToggle: {
        const auto success = [pending](const QString &resultingName, const QString &previous, bool noop) {
            AgentToolResult result;
            result.status = AgentToolResult::Status::Ok;
            result.summary = (pending.enable
                                  ? QCoreApplication::translate("AgentLauncherTools", "已启用：%1（原文件名 %2）")
                                  : QCoreApplication::translate("AgentLauncherTools", "已禁用：%1（原文件名 %2）"))
                                 .arg(resultingName, previous);
            result.data = QJsonObject{{QStringLiteral("fileName"), resultingName},
                                      {QStringLiteral("enabled"), pending.enable},
                                      {QStringLiteral("previous"), previous},
                                      {QStringLiteral("egress"), pending.egress}};
            if (noop) {
                result.summary = pending.enable
                    ? QCoreApplication::translate("AgentLauncherTools", "该模组已处于启用状态：%1").arg(pending.fileName)
                    : QCoreApplication::translate("AgentLauncherTools", "该模组已处于禁用状态：%1").arg(pending.fileName);
                result.data.insert(QStringLiteral("noop"), true);
            }
            return result;
        };
        QString problem;
        if (!pending.workspaceId.isEmpty()) {
            AgentWorkspaceStore workspaces;
            AgentWorkspaceRecord workspace;
            if (!workspaces.load(pending.workspaceId, &workspace, &problem)) {
                return errorResult(Agent::ErrorKind::ToolError, problem,
                                   QStringLiteral("not_found"));
            }
            const QString mods = workspace.rootPath + QStringLiteral("/versions/") +
                                 workspace.versionId + QStringLiteral("/mods");
            const QString from = mods + QLatin1Char('/') + pending.fileName;
            QString toName = pending.fileName;
            if (pending.enable) {
                // 去掉的是整个 `.disabled`（9 个字符），不是 `.jar.disabled` 的尾巴 ——
                // 这里以前写的是 chop(5)，会把 `x.jar.disabled` 变成 `x.jar.dis`：
                // 工具回 Ok，盘上却是一个**谁也认不出**的文件（r138 真机记录）。
                if (toName.endsWith(QStringLiteral(".disabled"))) {
                    toName.chop(int(qstrlen(".disabled")));
                }
            } else if (!toName.endsWith(QStringLiteral(".disabled"))) {
                toName += QStringLiteral(".disabled");
            }
            const QString expectedSuffix = pending.enable ? QStringLiteral(".jar")
                                                          : QStringLiteral(".jar.disabled");
            if (!toName.endsWith(expectedSuffix)) {
                return errorResult(Agent::ErrorKind::ToolError,
                                   QCoreApplication::translate(
                                       "AgentLauncherTools",
                                       "模组文件名异常（%1），未修改任何文件。")
                                       .arg(toName),
                                   QStringLiteral("invalid_arguments"));
            }
            const QString to = mods + QLatin1Char('/') + toName;
            if (QFileInfo::exists(to) || !QFile::rename(from, to)) {
                return errorResult(Agent::ErrorKind::ToolError,
                                   QCoreApplication::translate("AgentLauncherTools", "工作区中的模组重命名失败。"),
                                   QStringLiteral("not_found"));
            }
            return success(toName, pending.fileName, false);
        }
        const auto current = [this, pending, alive = m_alive] {
            if (!alive->load() || !m_async.contains(pending.call.id)) return false;
            QString why;
            const auto context = m_provider ? m_provider(&why) : AgentToolContext{};
            return why.isEmpty() && context.sessionId == pending.context.sessionId &&
                   context.gameRootId == pending.context.gameRootId &&
                   context.instanceId == pending.context.instanceId;
        };
        return runHostAsync(pending.call, QCoreApplication::translate("AgentLauncherTools", "正在切换模组状态…"),
            QStringLiteral("not_found"), [this, pending, success, current](const AgentToolSink &sink, QString *) {
                m_host->setModEnabledAsync(pending.context.instanceId, pending.fileName, pending.enable, current,
                    [this, pending, success, sink, alive = m_alive](bool ok, const QString &previous,
                                                                  const QString &why, bool noop) {
                        if (!alive->load()) return;
                        if (!ok) {
                            sink(pending.call, errorResult(Agent::ErrorKind::ToolError,
                                why.isEmpty() ? QCoreApplication::translate("AgentLauncherTools", "会话已变化，未修改模组。") : why,
                                QStringLiteral("not_found")));
                            return;
                        }
                        QString name = pending.fileName;
                        if (!noop && pending.enable && name.endsWith(QStringLiteral(".disabled")))
                            name.chop(int(qstrlen(".disabled")));
                        else if (!noop && !pending.enable && !name.endsWith(QStringLiteral(".disabled")))
                            name += QStringLiteral(".disabled");
                        sink(pending.call, success(name, previous, noop));
                    });
                return true;
            });
    }
    case Pending::Kind::JavaSelect: {
        QString problem;
        if (!m_host->selectJava(pending.javaMajor, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               problem.isEmpty()
                                   ? QCoreApplication::translate("AgentLauncherTools",
                                                                 "无法选择该 Java 主版本。")
                                   : problem,
                               QStringLiteral("invalid_arguments"));
        }
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary =
            QCoreApplication::translate("AgentLauncherTools", "已选择本机 Java %1。")
                .arg(pending.javaMajor);
        result.data = QJsonObject{{QStringLiteral("selected"), pending.javaMajor},
                                  {QStringLiteral("ok"), true},
                                  {QStringLiteral("egress"), pending.egress}};
        return result;
    }
    case Pending::Kind::UpgradePreflight:
        return startUpgradePreflight(pending);
    case Pending::Kind::ModRemove: {
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        QString problem;
        if (!workspaces.load(pending.workspaceId, &workspace, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem,
                               QStringLiteral("not_found"));
        }
        const QString mods = workspace.rootPath + QStringLiteral("/versions/") +
                             workspace.versionId + QStringLiteral("/mods");
        const QString path = mods + QLatin1Char('/') + pending.fileName;
        if (!QFileInfo(path).isFile()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentLauncherTools", "工作区的 mods 目录中没有该文件。"),
                               QStringLiteral("not_found"));
        }
        if (!QFile::remove(path)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentLauncherTools", "工作区中的模组删除失败（文件被占用）。"),
                               QStringLiteral("integrity_failure"));
        }
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QCoreApplication::translate("AgentLauncherTools",
                                                    "已从工作区删除：%1（提交前不改动原实例）")
                             .arg(pending.fileName);
        result.data = QJsonObject{{QStringLiteral("fileName"), pending.fileName},
                                  {QStringLiteral("removed"), true},
                                  {QStringLiteral("workspaceId"), pending.workspaceId},
                                  {QStringLiteral("egress"), pending.egress}};
        return result;
    }
    case Pending::Kind::BackupCreate:
        return startBackupCreate(pending);
    case Pending::Kind::BackupRestore:
        return startBackupRestore(pending);
    case Pending::Kind::LoaderInstall:
        return startLoaderInstall(pending);
    case Pending::Kind::LoaderAttach: {
        AgentToolResult out;
        QString problem;
        if (!attachLoaderToInstance(pending, &out, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem,
                               QStringLiteral("not_found"));
        }
        return out;
    }
    case Pending::Kind::LoaderRollback: {
        const AgentLoaderTransaction::Record record =
            AgentLoaderTransaction::load(pending.recordId);
        // 写回前先给当前 versions/<id>/<id>.json 存一份可校验快照，保证完全访问下可一键还原。
        QString preRollbackRecordId;
        if (!record.id.isEmpty() && !record.relativeJsonPath.isEmpty()) {
            const QString target = AppPaths::minecraftDir() + QLatin1Char('/') +
                                   record.relativeJsonPath;
            QFile current(target);
            const bool currentExists = current.open(QIODevice::ReadOnly);
            const QByteArray currentBytes = currentExists ? current.readAll() : QByteArray();
            if (currentExists) current.close();
            const QString currentSha =
                currentExists
                    ? QString::fromLatin1(
                          QCryptographicHash::hash(currentBytes, QCryptographicHash::Sha256)
                              .toHex())
                    : QString();
            const bool willModify = record.oldSha256.isEmpty()
                                        ? currentExists
                                        : (!currentExists || currentSha != record.oldSha256);
            if (willModify) {
                QString currentLoaderId;
                if (currentExists) {
                    currentLoaderId = QJsonDocument::fromJson(currentBytes)
                                          .object()
                                          .value(QStringLiteral("inheritsFrom"))
                                          .toString();
                }
                // 记录里还有哪几份（meta / 客户端 jar）就一并存 pre-image：
                // 扁平实例的回滚会动那几份，只存 json 的话「撤销回滚」还原不回去。
                QList<AgentLoaderTransaction::FilePreImage> extras;
                for (const AgentLoaderTransaction::ExtraFile &file : record.extraFiles) {
                    AgentLoaderTransaction::FilePreImage image;
                    image.relativePath = file.relativePath;
                    QFile extra(AppPaths::minecraftDir() + QLatin1Char('/') + file.relativePath);
                    if (extra.open(QIODevice::ReadOnly)) {
                        image.bytes = extra.readAll();
                        image.existed = true;
                        extra.close();
                    }
                    extras.append(image);
                }
                AgentLoaderTransaction::Record preRecord;
                QString prepProblem;
                if (!AgentLoaderTransaction::prepare(record.instanceId, record.relativeJsonPath,
                                                     currentBytes, currentExists, extras,
                                                     currentLoaderId,
                                                     record.oldLoaderId, &preRecord,
                                                     &prepProblem)) {
                    return errorResult(Agent::ErrorKind::ToolError, prepProblem,
                                       QStringLiteral("integrity_failure"));
                }
                // 标为 pre_rollback：不干扰 latestForInstance()，但 restore(preRollbackRecordId) 可还原。
                AgentLoaderTransaction::setState(preRecord.id, QStringLiteral("pre_rollback"),
                                                 QString(), nullptr);
                preRollbackRecordId = preRecord.id;
            }
        }
        bool already = false;
        QString problem;
        if (!AgentLoaderTransaction::restore(pending.recordId, &already, &problem)) {
            if (!preRollbackRecordId.isEmpty()) {
                AgentLoaderTransaction::setState(preRollbackRecordId, QStringLiteral("failed"),
                                                 problem, nullptr);
            }
            return errorResult(Agent::ErrorKind::ToolError, problem,
                               QStringLiteral("not_found"));
        }
        AgentLoaderTransaction::setState(pending.recordId, QStringLiteral("rolled_back"), QString(),
                                         nullptr);
        // 盘上那几份换回去了：宿主的 json / meta 缓存要丢掉，否则界面与启动参数还按新 json 算。
        if (m_host != nullptr) m_host->invalidateVersionCache(record.instanceId);
        AgentToolResult out;
        out.status = AgentToolResult::Status::Ok;
        out.summary = already
                          ? QCoreApplication::translate("AgentLauncherTools",
                                                        "此前已恢复（状态一致，无需再次修改）。")
                          : QCoreApplication::translate("AgentLauncherTools",
                                                        "已恢复原加载器配置；共享文件未删除。");
        // 回滚只恢复记录里那几份文件（json / meta / 客户端 jar）；加载器目录与 libraries
        // 一律保留（可能被别人共享）。版本 json 用记录里解析过的相对路径，改名实例
        // 里那份 `<旧名>.json` 不能按 `<id>.json` 硬拼。
        QJsonArray restored{record.relativeJsonPath.isEmpty()
                                ? QStringLiteral("versions/%1/%1.json").arg(record.instanceId)
                                : record.relativeJsonPath};
        for (const AgentLoaderTransaction::ExtraFile &file : record.extraFiles) {
            restored.append(file.relativePath);
        }
        out.data = QJsonObject{
            {QStringLiteral("success"), true},
            {QStringLiteral("alreadyMatched"), already},
            {QStringLiteral("restored"), restored},
            {QStringLiteral("retained"),
             QJsonArray{QStringLiteral("versions/%1/").arg(record.newLoaderId),
                        QStringLiteral("libraries/")}},
            {QStringLiteral("cleanupRequired"), false},
            {QStringLiteral("recordId"), record.id}};
        if (!preRollbackRecordId.isEmpty()) {
            out.data.insert(QStringLiteral("preRollbackRecordId"), preRollbackRecordId);
        }
        return out;
    }
    case Pending::Kind::ResourceInstall:
        return startResourceInstall(pending);
    }
    return errorResult(Agent::ErrorKind::Internal, QCoreApplication::translate("AgentLauncherTools", "未知审批类型。"),
                       QStringLiteral("unsupported_operation"));
}

AgentToolResult AgentLauncherTools::startBackupCreate(const Pending &pending) {
    return runHostAsync(
        pending.call, QCoreApplication::translate("AgentLauncherTools", "正在创建备份…"),
        QStringLiteral("not_found"),
        [this, pending](const AgentToolSink &sink, QString *problem) {
            return m_host->createBackupAsync(
                pending.context.sessionId, pending.context.instanceId, pending.plan,
                [this, pending, sink, alive = m_alive](
                    const AgentLauncherHost::BackupCreateResult &written) {
                    if (!alive->load()) return;  // 引擎已随关窗销毁
                    if (!written.ok) {
                        sink(pending.call, errorResult(Agent::ErrorKind::ToolError, written.problem,
                                                       QStringLiteral("not_found")));
                        return;
                    }
                    AgentToolResult result;
                    result.status = AgentToolResult::Status::Ok;
                    const int count = pending.plan.relativePaths.size() - int(written.skipped.size());
                    result.summary = QCoreApplication::translate("AgentLauncherTools", "备份完成：%1 个文件")
                                         .arg(count);
                    if (!written.skipped.isEmpty()) {
                        result.summary += QChar(0x0A);
                        result.summary += QCoreApplication::translate("AgentLauncherTools", "以下文件未能读取，未进入备份：%1").arg(written.skipped.join(QCoreApplication::translate("AgentLauncherTools", "、")));
                    }
                    result.data = QJsonObject{{QStringLiteral("backupId"), written.backupId},
                                              {QStringLiteral("scope"), pending.plan.scope},
                                              {QStringLiteral("files"), count},
                                              {QStringLiteral("bytes"), pending.plan.bytes},
                                              {QStringLiteral("skipped"),
                                               QJsonArray::fromStringList(written.skipped)},
                                              {QStringLiteral("owner"), QStringLiteral("agent")},
                                              {QStringLiteral("egress"), pending.egress}};
                    sink(pending.call, result);
                },
                problem);
        });
}

AgentToolResult AgentLauncherTools::startBackupRestore(const Pending &pending) {
    return runHostAsync(
        pending.call, QCoreApplication::translate("AgentLauncherTools", "正在还原备份…"),
        QStringLiteral("not_found"),
        [this, pending](const AgentToolSink &sink, QString *problem) {
            return m_host->restoreBackupAsync(
                pending.context.sessionId, pending.backup.backupId,
                [this, pending, sink, alive = m_alive](
                    const AgentLauncherHost::BackupRestoreResult &restored) {
                    if (!alive->load()) return;  // 引擎已随关窗销毁
                    if (!restored.ok) {
                        sink(pending.call, errorResult(Agent::ErrorKind::ToolError, restored.problem,
                                                       QStringLiteral("not_found")));
                        return;
                    }
                    AgentToolResult result;
                    result.status = AgentToolResult::Status::Ok;
                    result.summary = QCoreApplication::translate("AgentLauncherTools", "已恢复备份：%1")
                                         .arg(pending.backup.label);
                    if (!restored.skippedSettings.isEmpty()) {
                        result.summary += QChar(0x0A);
                        result.summary += QCoreApplication::translate("AgentLauncherTools", "以下设置在修复后被改过，未还原：%1").arg(restored.skippedSettings.join(QCoreApplication::translate("AgentLauncherTools", "、")));
                    }
                    if (!restored.keptModified.isEmpty()) {
                        result.summary += QChar(0x0A);
                        result.summary += BackupFiles::keptModifiedLine(restored.keptModified);
                    }
                    result.data = QJsonObject{
                        {QStringLiteral("backupId"), pending.backup.backupId},
                        {QStringLiteral("preRestoreBackupId"), restored.preRestoreBackupId},
                        {QStringLiteral("settingsSkipped"),
                         QJsonArray::fromStringList(restored.skippedSettings)},
                        {QStringLiteral("keptModified"),
                         QJsonArray::fromStringList(restored.keptModified)},
                        {QStringLiteral("egress"), pending.egress}};
                    sink(pending.call, result);
                },
                problem);
        });
}

AgentToolResult AgentLauncherTools::startLoaderInstall(const Pending &pending) {
    // 装一个**独立**的加载器目录：不碰任何实例的 json，所以这里不需要实例快照。
    // 但要留一份**安装记录**：装失败之后盘上会留下半成品目录，下一次得知道
    // 这次要装的是哪个 id、staging 在哪、哪些库没落下来。
    QString problem;
    AgentLoaderInstall::Record record;
    // 目标 id 先算一个估计值（Fabric/Quilt 由平台规则决定，Forge 系是
    // `<mc>-forge-<ver>` 那种形状）；算不出来也照装，只是核对那一步会跳过。
    const QString expectedId = [&] {
        const QString kind = pending.loaderKind.trimmed().toLower();
        if (kind == QStringLiteral("fabric") || kind.contains(QStringLiteral("fabric"))) {
            return QStringLiteral("fabric-loader-%1-%2")
                .arg(pending.loaderVersion, pending.minecraftVersion);
        }
        if (kind == QStringLiteral("quilt")) {
            return QStringLiteral("quilt-loader-%1-%2")
                .arg(pending.loaderVersion, pending.minecraftVersion);
        }
        return QString();
    }();
    if (!AgentLoaderInstall::prepare(pending.context.instanceId, pending.loaderKind,
                                     pending.loaderVersion, pending.minecraftVersion,
                                     expectedId, {}, &record, &problem,
                                     pending.context.sessionId)) {
        // 记录都没落下来就不开始下载：否则失败之后无处可查。
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("invalid_arguments"));
    }
    const QString versionPath = expectedId.isEmpty() ? QString() : AppPaths::versionDir(expectedId);
    // 开工前先问一句「这个游戏目录现在写得进去吗」：写不进去就当场把真正的原因
    // （要管理员）交给上层，而不是等下载器把它当成一个又一个「下载失败」。
    QString writeDetail;
    if (Elevation::probeWrite(AppPaths::minecraftDir(), &writeDetail) ==
        Elevation::WriteAccess::Denied) {
        AgentToolResult denied = errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentLauncherTools",
                                        "游戏目录当前为只读权限，需要管理员授权才能写入。"),
            QStringLiteral("elevation_required"));
        denied.data.insert(QStringLiteral("path"), AppPaths::minecraftDir());
        denied.data.insert(QStringLiteral("operation"), QStringLiteral("loader.install"));
        return denied;
    }
    const QFileInfo beforeInstall(versionPath);
    const bool mayOwnTarget = !versionPath.isEmpty() &&
                              InstanceFiles::validatePathSegment(expectedId).isEmpty() &&
                              !beforeInstall.exists() && !beforeInstall.isSymLink() &&
                              !beforeInstall.isJunction();
    // 终态收尾（#498）：宿主可能当场就回调（假宿主、已经装过同一版本），也可能十几分钟后才
    // 从主线程回来 —— 两种都由 `runHostAsync()` 摊平成「同步交结果」或「Pending + sink」。
    const auto finish = [this, pending, record, expectedId, versionPath, mayOwnTarget](
                            bool ok, const QString &installedId, const QString &failure) {
        AgentLoaderInstall::Record rec = record;  // 拷贝一份改：捕获进来的那份是 const
        if (!ok) {
            // 失败时**保留** staging 与记录：下一次定向恢复从它们开始，不重新下一遍。
            AgentLoaderInstall::setState(
                rec.id, QStringLiteral("failed"),
                failure.isEmpty()
                    ? QCoreApplication::translate("AgentLauncherTools", "加载器安装未能开始，或在安装过程中失败。")
                    : failure,
                nullptr);
            // 分类要按真实原因：写盘被 ACL 拦住时要管理员，不是网络错了 —— 两句话对用户和
            // 模型意味着完全不同的下一步（见 docs/features/AGENT.md）。
            const bool denied =
                Elevation::probeWrite(AppPaths::minecraftDir(), nullptr) ==
                Elevation::WriteAccess::Denied;
            AgentToolResult failureResult = errorResult(
                Agent::ErrorKind::ToolError,
                failure.isEmpty()
                    ? QCoreApplication::translate("AgentLauncherTools", "加载器安装失败。")
                    : failure,
                denied ? QStringLiteral("elevation_required") : QStringLiteral("network_error"));
            if (denied) {
                failureResult.data.insert(QStringLiteral("path"), AppPaths::minecraftDir());
                failureResult.data.insert(QStringLiteral("operation"),
                                          QStringLiteral("loader.install"));
            }
            return failureResult;
        }
        // 装完核对：目录在、json 可解析、声明的库都在。核对不过不谎报成功。
        rec.targetVersionId = expectedId;
        QString verifyProblem;
        bool flatJson = false;
        const bool verified = !expectedId.isEmpty() &&
                              AgentLoaderInstall::verifyInstalled(rec, &verifyProblem, &flatJson);
        AgentLoaderInstall::setState(
            rec.id, verified ? QStringLiteral("installed") : QStringLiteral("failed"),
            verified ? QString() : verifyProblem, nullptr);
        if (!verified && !expectedId.isEmpty()) {
            // 扁平版本目录（没有 `inheritsFrom`）现在是**合法形态**：核对通过就是装好了，
            // 结果里把 `layout` 告诉模型。只有真的缺东西才往下走清理那一路。
            // 其他地方核对不过：这次装出来的半成品版本目录不再留着，下一轮才不会撞到残缺目录。
            QString removed;
            if (mayOwnTarget && installedId == expectedId &&
                AppPaths::versionDir(expectedId) == versionPath) {
                AgentLoaderInstall::discardHalfInstalled(expectedId, &removed);
            }
            AgentToolResult failureResult = errorResult(
                Agent::ErrorKind::ToolError,
                verifyProblem.isEmpty()
                    ? QCoreApplication::translate("AgentLauncherTools", "加载器已安装，但核对未通过。")
                    : verifyProblem,
                QStringLiteral("integrity_failure"));
            if (!removed.isEmpty()) {
                failureResult.data.insert(QStringLiteral("removedVersionDir"), removed);
                failureResult.summary += QCoreApplication::translate("AgentLauncherTools",
                                                                     "（已清掉半成品版本目录 %1。）")
                                             .arg(removed);
            }
            return failureResult;
        }
        QJsonObject status;
        if (m_host == nullptr || !m_host->loaderStatus(pending.context.instanceId, &status, nullptr)) {
            status = {};
        }
        AgentToolResult done;
        done.status = AgentToolResult::Status::Ok;
        done.summary = QCoreApplication::translate("AgentLauncherTools",
                                                  "已安装加载器 %1 %2；如需使用，请再调用 loader.attach。")
                           .arg(pending.loaderKind, pending.loaderVersion);
        const QString finalLoaderId = !installedId.isEmpty() ? installedId : expectedId;
        done.data = QJsonObject{
            {QStringLiteral("loaderKind"), pending.loaderKind},
            {QStringLiteral("loaderVersion"), pending.loaderVersion},
            {QStringLiteral("minecraftVersion"), pending.minecraftVersion},
            {QStringLiteral("targetVersionId"), expectedId},
            {QStringLiteral("installedLoaderId"), finalLoaderId},
            // 同一值的另一个字段名：计划里写 `step:N.result.data.loaderId` 或
            // `installedLoaderId` 都取得到，不用猜是哪一个。
            {QStringLiteral("loaderId"), finalLoaderId},
            // 装出来的目录是哪种形状：扁平自包含（flat）还是继承型薄壳（inherited）。
            // `loader.attach` 按这个分两条路走，模型看得到就知道下一步会发生什么。
            {QStringLiteral("layout"), flatJson ? QStringLiteral("flat")
                                                : QStringLiteral("inherited")},
            {QStringLiteral("createdNewDir"), mayOwnTarget},
            {QStringLiteral("installRecordId"), rec.id},
            {QStringLiteral("verified"), verified},
            {QStringLiteral("attached"), false},
            {QStringLiteral("nextStep"),
             QCoreApplication::translate(
                 "AgentLauncherTools",
                 "loader.attach（对同一版本执行 attach 不会产生改动；如需重建档案，请安装其他版本后再 attach）")},
            {QStringLiteral("currentLoaderId"), status.value(QStringLiteral("loaderId"))}};
        return done;
    };
    return runHostAsync(
        pending.call, QCoreApplication::translate("AgentLauncherTools", "正在安装加载器…"),
        QStringLiteral("network_error"),
        [this, pending, record, finish](const AgentToolSink &sink, QString *problem) {
            const bool started = m_host->installLoaderVersion(
                pending.minecraftVersion, pending.loaderKind, pending.loaderVersion,
                [sink, pending, finish, alive = m_alive](bool ok, const QString &loaderId,
                                                         const QString &message) {
                    if (!alive->load()) return;  // 引擎已随关窗销毁
                    sink(pending.call, finish(ok, loaderId, ok ? QString() : message));
                },
                problem);
            if (started) return true;
            // 没能开始：记录照样标失败（staging 留着给下一次定向恢复），结果当场交回。
            sink(pending.call, finish(false, QString(), problem != nullptr ? *problem : QString()));
            return true;
        });
}
