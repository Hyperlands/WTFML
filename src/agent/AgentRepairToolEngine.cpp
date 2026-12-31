/**
 * @file AgentRepairToolEngine.cpp
 * @brief 事务工具的参数、审批与异步交付（见 .hpp）。
 */

#include "AgentRepairToolEngine.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentAutoSafe.hpp"
#include "AgentCrashSnapshot.hpp"
#include "AgentDiagnosticProjection.hpp"
#include "AgentEgressPolicy.hpp"
#include "AgentMixinOwnership.hpp"
#include "AgentPaths.hpp"
#include "AgentRedaction.hpp"
#include "AgentRepairCases.hpp"
#include "AgentTestLaunchToolEngine.hpp"
#include "AgentWorkspaceStore.hpp"

#include "../util/AppPaths.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUuid>

namespace {

/// 验证失败时扫工作区 JAR 认 mixin 归属的条数上限（与 `diagnostics.crashSnapshot` 同一个量级）。
constexpr int kMixinScanMaxJars = 300;

QJsonObject stringField(const QString &type, int maxLength,
                        const QString &description = QString()) {
    QJsonObject field{{QStringLiteral("type"), type}, {QStringLiteral("maxLength"), maxLength}};
    if (!description.isEmpty()) field.insert(QStringLiteral("description"), description);
    return field;
}

QJsonObject integerField(int maximum) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                       {QStringLiteral("maximum"), maximum}};
}

QJsonObject enumField(const QStringList &values) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("enum"), QJsonArray::fromStringList(values)}};
}

QJsonObject objectSchema(const QString &required, const QJsonObject &properties) {
    QJsonArray requiredArray;
    if (!required.isEmpty()) requiredArray.append(required);
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("required"), requiredArray},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

AgentToolSpec spec(const QString &name, const QString &displayName, const QString &description,
                   AgentRisk risk, const QJsonObject &schema) {
    return AgentToolSpec{name, displayName, description, risk, schema};
}

QJsonObject localEgress() {
    return QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                       {QStringLiteral("decision"), QStringLiteral("auto")},
                       {QStringLiteral("reason"),
                        QCoreApplication::translate("AgentRepairToolEngine",
                                                    "事务仅在本机工作区进行，不发送文件内容")},
                       {QStringLiteral("redactionHits"), 0}};
}

QStringList parseScopes(const QJsonValue &value, QString *problem) {
    QStringList scopes;
    QStringList parts;
    if (value.isArray()) {
        for (const QJsonValue &item : value.toArray()) {
            if (item.isString()) parts.append(item.toString());
        }
    } else {
        parts = value.toString().split(QLatin1Char(','), Qt::SkipEmptyParts);
    }
    for (const QString &raw : parts) {
        const QString scope = raw.trimmed();
        if (!AgentRepairTransactionStore::validScope(scope)) {
            if (problem != nullptr) *problem = QStringLiteral("Unknown repair scope: %1").arg(scope);
            return {};
        }
        if (!scopes.contains(scope)) scopes.append(scope);
    }
    if (scopes.isEmpty()) {
        if (problem != nullptr) *problem = QStringLiteral("Select at least one repair scope.");
        return {};
    }
    return scopes;
}

/// 病例库的动作标签有界词表：范围、设置键、改动文件的目录与类别。故意不含自由文本，
/// 相对路径明细只留在本地 JSON 里。
QString casePathClass(const QString &relativePath) {
    if (relativePath.startsWith(QStringLiteral("mods/"))) return QStringLiteral("mods");
    if (relativePath.startsWith(QStringLiteral("config/")) ||
        relativePath.startsWith(QStringLiteral("defaultconfigs/"))) {
        return QStringLiteral("config");
    }
    if (relativePath.contains(QLatin1Char('/'))) return QStringLiteral("sub");
    return QStringLiteral("root");
}

QString caseChangeClass(const AgentRepairFileChange &change) {
    const QString suffix = QStringLiteral(":") + casePathClass(change.relativePath);
    switch (change.kind) {
    case AgentRepairFileChange::Kind::Added:
        return QStringLiteral("added") + suffix;
    case AgentRepairFileChange::Kind::Deleted:
        return QStringLiteral("deleted") + suffix;
    case AgentRepairFileChange::Kind::Modified:
        break;
    }
    return (change.relativePath.endsWith(QStringLiteral(".jar.disabled"))
                ? QStringLiteral("disabled")
                : QStringLiteral("changed")) +
           suffix;
}

/// 事务有没有原件备份（提交时写的那份；旧事务读事务目录里的 `backups/`）。
bool hasBackupFor(const AgentRepairTransactionRecord &record) {
    const QString legacyBackupRoot = AgentPaths::transactionsDir() + QLatin1Char('/') +
                                     record.id + QStringLiteral("/backups");
    const QString backupRoot = record.backupPath.isEmpty()
                                   ? legacyBackupRoot
                                   : record.backupPath + QStringLiteral("/files");
    return !record.backupPath.isEmpty() || QDir(backupRoot).exists();
}

/// 事务是不是「草稿/未提交」：未进入提交阶段且没有原件备份。与 `AgentRepairRunner::finish()`
/// 里 `uncommitted` 的判据一致 —— 这种事务只需关闭，原实例一个字节都不碰。
bool isDraftTransaction(const AgentRepairTransactionRecord &record) {
    const QString legacyBackupRoot = AgentPaths::transactionsDir() + QLatin1Char('/') +
                                     record.id + QStringLiteral("/backups");
    const bool hasLegacyBackup =
        record.backupPath.isEmpty() && QDir(legacyBackupRoot).exists();
    return record.isUncommitted(hasLegacyBackup);
}

/// 已有活动事务时给模型的结构化事实：事务与工作区、是不是本会话开的、登记还读不读得到、
/// 有没有原件备份、工作区里改了几个文件、算不算草稿。模型据此决定 `repair.recover` 走哪一边。
QJsonObject activeTransactionJson(const AgentRepairTransactionRecord &record,
                                  const AgentToolContext &context) {
    AgentWorkspaceStore workspaces;
    AgentWorkspaceRecord workspace;
    QString workspaceProblem;
    const bool loadable = workspaces.load(record.workspaceId, &workspace, &workspaceProblem);
    int changedFiles = 0;
    if (loadable) {
        const QString workspaceRoot = workspace.rootPath + QStringLiteral("/versions/") +
                                      workspace.versionId;
        QString diffProblem;
        changedFiles = AgentRepairTransactionStore::diff(workspaceRoot, record.baseline,
                                                        record.scopes, &diffProblem)
                           .size();
    }
    return QJsonObject{
        {QStringLiteral("transactionId"), record.id},
        {QStringLiteral("workspaceId"), record.workspaceId},
        {QStringLiteral("state"), record.state},
        {QStringLiteral("updatedAt"), record.updatedAt.toString(Qt::ISODate)},
        {QStringLiteral("sameSession"),
         !record.sessionId.isEmpty() && record.sessionId == context.sessionId},
        {QStringLiteral("workspaceLoadable"), loadable},
        {QStringLiteral("hasBackup"), hasBackupFor(record)},
        {QStringLiteral("changedFiles"), changedFiles},
        {QStringLiteral("draft"), isDraftTransaction(record)},
        {QStringLiteral("uncommitted"), isDraftTransaction(record)},
    };
}

QString textPreview(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    const QByteArray bytes = file.read(8192);
    return QString::fromUtf8(bytes);
}

/// `symptomKey` 里的空白（空格、制表、换行）归一成一个 `_`：模型照着崩溃日志写成
/// "java.lang.OutOfMemoryError: Java heap space" 时不该整条被拒。其余字符原样保留，
/// 由 `AgentRepairCase::validSignature` 判。
QString normalizedSymptomKey(const QString &raw) {
    QString result;
    bool pendingSeparator = false;
    for (const QChar ch : raw.trimmed()) {
        if (ch.isSpace()) {
            pendingSeparator = !result.isEmpty();
            continue;
        }
        if (pendingSeparator) {
            result += QLatin1Char('_');
            pendingSeparator = false;
        }
        result += ch;
    }
    return result;
}

}  // namespace

AgentRepairToolEngine::AgentRepairToolEngine(AgentRepairHost *repairHost,
                                             AgentLaunchHost *launchHost,
                                             ContextProvider provider)
    : m_repairHost(repairHost), m_launchHost(launchHost), m_provider(std::move(provider)) {}

AgentRepairToolEngine::~AgentRepairToolEngine() { m_alive->store(false); }

bool AgentRepairToolEngine::committing() const { return m_committing; }

void AgentRepairToolEngine::setHosts(AgentRepairHost *repairHost, AgentLaunchHost *launchHost) {
    m_repairHost = repairHost;
    m_launchHost = launchHost;
}

QList<AgentToolSpec> AgentRepairToolEngine::specs() {
    const QJsonObject beginSchema = objectSchema(
        QStringLiteral("scopes"),
        {{QStringLiteral("scopes"),
          QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                      {QStringLiteral("maxItems"), 5},
                      {QStringLiteral("items"), enumField(AgentRepairTransactionStore::validScopes())}}},
         {QStringLiteral("testWorlds"),
          QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                      {QStringLiteral("maxItems"), 20},
                      {QStringLiteral("items"), stringField(QStringLiteral("string"), 128)}}},
         {QStringLiteral("diskBudgetMb"),
          QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                      {QStringLiteral("minimum"), 1},
                      {QStringLiteral("maximum"), 32768},
                      {QStringLiteral("description"),
                       QStringLiteral("Optional. Disk budget for this transaction's scope in MB "
                                      "(max 32768). Omit it and the launcher grants a budget from "
                                      "the measured scope size; a value smaller than the measured "
                                      "scope is raised to it.")}}},
         {QStringLiteral("symptomKey"),
          stringField(QStringLiteral("string"), AgentRepairCase::maxSignatureChars(),
                      QStringLiteral("Crash signature copied from diagnostics.crashSnapshot.signature. "
                                     "Only letters, digits and _ . : + | - are kept; whitespace is "
                                     "replaced with _."))}});
    const QJsonObject txSchema = objectSchema(
        QStringLiteral("transactionId"),
        {{QStringLiteral("transactionId"), stringField(QStringLiteral("string"), 80)}});
    const QJsonObject quickPlay = objectSchema(
        QString(), {{QStringLiteral("world"), stringField(QStringLiteral("string"), 128)}});
    const QJsonObject verifySchema = objectSchema(
        QStringLiteral("transactionId"),
        {{QStringLiteral("transactionId"), stringField(QStringLiteral("string"), 80)},
         {QStringLiteral("timeoutSeconds"), integerField(600)},
         {QStringLiteral("settleSeconds"), integerField(60)},
         {QStringLiteral("milestone"),
          enumField({QStringLiteral("process_started"), QStringLiteral("main_menu"),
                     QStringLiteral("world_loaded")})},
         {QStringLiteral("quickPlay"), quickPlay},
         {QStringLiteral("repeat"), integerField(3)},
         {QStringLiteral("keepWorkspaceOnFailure"),
          QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")},
                      {QStringLiteral("description"),
                       QStringLiteral("Keep the transaction workspace when verification fails so you "
                                      "can diagnose, apply follow-up fixes and re-run repair.verify "
                                      "in the same workspace, or roll back later; default false "
                                      "rolls back automatically under Auto-safe.")}}}});
    const QJsonObject finishSchema = objectSchema(
        QStringLiteral("transactionId"),
        {{QStringLiteral("transactionId"), stringField(QStringLiteral("string"), 80)},
         {QStringLiteral("action"),
          enumField({QStringLiteral("commit"), QStringLiteral("rollback")})},
         {QStringLiteral("allowNonFatal"),
          QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")},
                      {QStringLiteral("description"),
                       QStringLiteral("Commit even though repair.verify reported failure, when its "
                                      "data.verificationOverridable is true (the target symptom is "
                                      "gone and only environment noise remains). Each such commit "
                                      "still needs the user's confirmation; never set it when the "
                                      "game did not reach the milestone.")}}}});
    const QJsonObject recoverSchema = objectSchema(
        QStringLiteral("transactionId"),
        {{QStringLiteral("transactionId"), stringField(QStringLiteral("string"), 80)},
         {QStringLiteral("action"),
          enumField({QStringLiteral("rollback"), QStringLiteral("adopt")})}});
    return {
        spec(QStringLiteral("repair.begin"), QCoreApplication::translate("AgentRepairToolEngine", "开始修复事务"),
             QStringLiteral("复制隔离工作区并记录基线；后续写工具用 workspaceId 落到工作区。"),  // i18n-ignore
             AgentRisk::Write, beginSchema),
        spec(QStringLiteral("repair.diff"), QCoreApplication::translate("AgentRepairToolEngine", "查看事务差异"),
             QStringLiteral("列出工作区相对基线的改动文件、哈希和配置预览。"),  // i18n-ignore
             AgentRisk::ReadOnly, txSchema),
        spec(QStringLiteral("repair.verify"), QCoreApplication::translate("AgentRepairToolEngine", "验证修复事务"),
             QStringLiteral("在事务工作区跑测试启动，记录里程碑/崩溃/超时到事务日志；"  // i18n-ignore
                            "失败文本点名 mixin 配置时，按工作区 JAR 的声明把配置归属到模组（mixinOwners）。"),  // i18n-ignore
             AgentRisk::Command, verifySchema),
        spec(QStringLiteral("repair.finish"), QCoreApplication::translate("AgentRepairToolEngine", "提交或回滚事务"),
             QStringLiteral("commit 先备份再重放差异；rollback 丢弃工作区。"  // i18n-ignore
                            "验证只剩环境噪音（verificationOverridable=true）时可以传 allowNonFatal 提交，"  // i18n-ignore
                            "每次都要用户确认。"),  // i18n-ignore
             AgentRisk::Write, finishSchema),
        spec(QStringLiteral("repair.status"), QCoreApplication::translate("AgentRepairToolEngine", "查看修复事务"),
             QStringLiteral("列出活动/中断事务、状态和验证结果；不返回本机路径。"),  // i18n-ignore
             AgentRisk::ReadOnly, objectSchema(QString(), {})),
        spec(QStringLiteral("repair.recover"), QCoreApplication::translate("AgentRepairToolEngine", "恢复遗留事务"),
             QStringLiteral("处理别的会话留下的活动事务：rollback 结束草稿事务（未提交、无备份、无设置待恢复）；"  // i18n-ignore
                            "adopt 把它绑到当前会话接着做。repair.begin 报 transaction_conflict 时先走这里。"),  // i18n-ignore
             AgentRisk::Write, recoverSchema),
    };
}

QJsonArray AgentRepairToolEngine::schemas() const {
    QJsonArray result;
    for (const AgentToolSpec &item : specs()) {
        result.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), AgentToolRegistry::wireName(item.name)},
                         {QStringLiteral("description"), item.description},
                         {QStringLiteral("parameters"), item.schema}}}});
    }
    return result;
}

bool AgentRepairToolEngine::handles(const QString &internalName) const {
    return internalName == QStringLiteral("repair.begin") ||
           internalName == QStringLiteral("repair.diff") ||
           internalName == QStringLiteral("repair.verify") ||
           internalName == QStringLiteral("repair.finish") ||
           internalName == QStringLiteral("repair.recover") ||
           internalName == QStringLiteral("repair.status");
}

AgentToolResult AgentRepairToolEngine::errorResult(Agent::ErrorKind kind,
                                                   const QString &message,
                                                   const QString &errorCode) const {
    AgentToolResult result;
    result.status = kind == Agent::ErrorKind::EgressBlocked ? AgentToolResult::Status::Blocked
                                                            : AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    // 标准错误码：`AgentToolError` 按码判可重试与封口，报告里的失败分类才分得开。
    if (!errorCode.isEmpty()) result.data.insert(QStringLiteral("errorCode"), errorCode);
    return result;
}

void AgentRepairToolEngine::deliver(const Agent::ToolCall &call, const AgentToolResult &result) {
    m_active = false;
    m_activeCall = {};
    m_committing = false;
    m_beginActive = false;
    m_autoRollbackActive = false;
    m_autoRollbackBase = {};
    m_autoRollbackCall = {};
    if (m_sink) m_sink(call, result);
}

AgentToolResult AgentRepairToolEngine::approvalRequired(const Pending &pending) {
    const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_pending.insert(approvalId, pending);
    const QString backupHint =
        pending.backupHint.isEmpty()
            ? QCoreApplication::translate("AgentRepairToolEngine", "事务只写隔离工作区；提交前会再核对源文件哈希。")
            : pending.backupHint;
    const QJsonObject egress = pending.egress.isEmpty() ? localEgress() : pending.egress;
    QJsonObject request = AgentApprovalPolicy::request(
        pending.call.name, pending.displayName, pending.context.instanceName, pending.summary,
        pending.preview, QString(), backupHint, egress);
    request.insert(QStringLiteral("approvalId"), approvalId);
    // 预算超过自动上限的那张卡不归计划批准与 Auto-safe 覆盖：复合层看到这一位就不替用户点
    // 「允许」，花的是真盘空间，得用户自己点头。
    if (pending.requiresBudgetConfirm) {
        request.insert(QStringLiteral("budgetRequiresConfirm"), true);
    }
    // 验证没过仍要提交的那张卡：计划批准与 Auto-safe 都不替用户点「允许」。
    if (pending.requiresUserConfirm) {
        request.insert(QStringLiteral("requiresUserConfirm"), true);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::ApprovalRequired;
    result.summary = pending.summary;
    result.approval = request;
    return result;
}

AgentToolResult AgentRepairToolEngine::invoke(const Agent::ToolCall &call) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec toolSpec = AgentToolRegistry::find(internal);
    if (!handles(internal) || toolSpec.name.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "未知工具。"),
                           QStringLiteral("unsupported_operation"));
    }
    QString problem;
    if (!AgentToolRegistry::validateArguments(toolSpec.schema, call.arguments, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("invalid_arguments"));
    }
    QString contextProblem;
    const AgentToolContext context =
        m_provider != nullptr ? m_provider(&contextProblem) : AgentToolContext{};
    if (!contextProblem.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, contextProblem,
                           QStringLiteral("missing_required_context"));
    }
    if (internal == QStringLiteral("repair.begin")) return handleBegin(call, context);
    if (internal == QStringLiteral("repair.diff")) return handleDiff(call, context);
    if (internal == QStringLiteral("repair.verify")) return handleVerify(call, context);
    if (internal == QStringLiteral("repair.finish")) return handleFinish(call, context);
    if (internal == QStringLiteral("repair.recover")) return handleRecover(call, context);
    if (internal == QStringLiteral("repair.status")) return handleStatus(call, context);
    return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "工具未实现。"),
                       QStringLiteral("unsupported_operation"));
}

AgentToolResult AgentRepairToolEngine::handleBegin(const Agent::ToolCall &call,
                                                   const AgentToolContext &context) {
    if (m_active) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "已有事务操作在运行。"),
                           QStringLiteral("transaction_conflict"));
    }
    if (m_repairHost == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "修复事务宿主未接入。"),
                           QStringLiteral("unsupported_operation"));
    }
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    QString problem;
    QStringList scopes = parseScopes(call.arguments.value(QStringLiteral("scopes")), &problem);
    if (scopes.isEmpty()) return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("invalid_arguments"));
    AgentRepairTransactionRecord active;
    if (m_store.activeForInstance(context.instanceId, &active, &problem)) {
        // 有活动事务就不能再开一个：把遗留事务的事实摆出来，模型直接走 repair.recover，
        // 不必靠 amendPlan + 重新审批去回滚。
        AgentToolResult conflict = errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentRepairToolEngine", "该实例已有活动事务 %1（状态 %2）。请先使用 repair.recover：rollback 结束未提交事务（含无备份的 failed 事务），adopt 绑定到当前会话。")
                .arg(active.id, active.state),
            QStringLiteral("transaction_conflict"));
        conflict.data.insert(QStringLiteral("activeTransaction"),
                             activeTransactionJson(active, context));
        conflict.data.insert(QStringLiteral("suggestedAction"), QStringLiteral("repair.recover"));
        return conflict;
    }
    const QString symptomKey =
        normalizedSymptomKey(call.arguments.value(QStringLiteral("symptomKey")).toString());
    if (!symptomKey.isEmpty() && !AgentRepairCase::validSignature(symptomKey)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentRepairToolEngine", "symptomKey 只允许字母、数字和 _.:+|-，最多 %1 个字符。")
                               .arg(AgentRepairCase::maxSignatureChars()),
                           QStringLiteral("invalid_arguments"));
    }
    // 预算：模型给的 `diskBudgetMb` 只作参考，实测范围才是依据。宿主能预检就先判一次：
    // 硬上限之外直接拒（不必先弹一张批不了的卡），超过自动上限的那一档要用户点头。
    AgentRepairBudgetRequest budget;
    budget.sessionId = context.sessionId;
    budget.sessionTitle = context.sessionTitle;
    const QJsonValue budgetValue = call.arguments.value(QStringLiteral("diskBudgetMb"));
    if (budgetValue.isDouble()) budget.requestedMb = static_cast<qint64>(budgetValue.toDouble());
    QString measureProblem;
    qint64 scopeBytes = 0;
    const bool measured =
        m_repairHost->measureTransaction(context.instanceId, scopes, &scopeBytes, &measureProblem);
    AgentRepairBudget::Decision decision;
    if (measured) {
        decision = AgentRepairBudget::decide(scopeBytes, budget.requestedMb);
        if (!decision.ok) {
            AgentToolResult refused = errorResult(Agent::ErrorKind::ToolError, decision.problem,
                                                  decision.errorCode);
            refused.data.insert(QStringLiteral("scopeBytes"), scopeBytes);
            refused.data.insert(QStringLiteral("requiredBytes"), decision.requiredBytes);
            refused.data.insert(QStringLiteral("hardCeilingBytes"),
                                AgentRepairBudget::kHardCeilingBytes);
            return refused;
        }
    }
    AgentApprovalPolicy::Context policyContext;
    policyContext.sessionId = context.sessionId;
    policyContext.instanceId = context.instanceId;
    policyContext.strictEgress = context.strictEgress;
    policyContext.permissionMode = context.permissionMode;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }

    Pending pending;
    pending.kind = Pending::Kind::Begin;
    pending.call = call;
    pending.context = context;
    pending.scopes = scopes;
    pending.symptomKey = symptomKey;
    pending.displayName = QCoreApplication::translate("AgentRepairToolEngine", "创建修复事务");
    pending.summary = QCoreApplication::translate("AgentRepairToolEngine", "为「%1」创建隔离工作区，范围：%2。")
                          .arg(context.instanceName.isEmpty() ? context.instanceId : context.instanceName,
                               scopes.join(QCoreApplication::translate("AgentRepairToolEngine", "、")));
    pending.preview = QCoreApplication::translate("AgentRepairToolEngine", "提交前需要用 repair.verify 验证；commit 会先备份原文件并核对基线。");
    pending.budget = budget;
    if (measured) {
        pending.scopeBytes = scopeBytes;
        pending.budgetBytes = decision.grantBytes;
        pending.grantedBy = decision.grantedBy;
        pending.requiresBudgetConfirm = decision.needsUserConfirm;
        pending.summary += QCoreApplication::translate("AgentRepairToolEngine", "实际范围 %1 MB，本次预算 %2 MB。")
                               .arg(scopeBytes / (1024 * 1024))
                               .arg(decision.grantBytes / (1024 * 1024));
        if (decision.needsUserConfirm) {
            pending.preview += QCoreApplication::translate("AgentRepairToolEngine", "本次预算超过自动上限 %1 MB，确认后才会开始复制。")
                                   .arg(AgentRepairBudget::kAutoCeilingBytes / (1024 * 1024));
        }
    }
    return approvalRequired(pending);
}

AgentToolResult AgentRepairToolEngine::handleDiff(const Agent::ToolCall &call,
                                                  const AgentToolContext &context) {
    AgentRepairTransactionRecord record;
    QString problem;
    if (!m_store.load(call.arguments.value(QStringLiteral("transactionId")).toString(), &record,
                      &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    if (record.state == QStringLiteral("preparing") || record.state == QStringLiteral("copying")) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "事务仍在准备工作区。"),
                           QStringLiteral("missing_required_context"));
    }
    AgentWorkspaceStore workspaceStore;
    AgentWorkspaceRecord workspace;
    if (!workspaceStore.load(record.workspaceId, &workspace, &problem)) {
        AgentToolResult failed =
            errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
        // 登记读不出来（与 id 不匹配、登记被删）：先看事务状态，再按需恢复或认领。
        const QJsonObject hint = AgentWorkspaceStore::registrationRecoveryHint();
        for (auto it = hint.begin(); it != hint.end(); ++it) {
            failed.data.insert(it.key(), it.value());
        }
        return failed;
    }
    const QString workspaceRoot = workspace.rootPath + QStringLiteral("/versions/") +
                                  workspace.versionId;
    const QList<AgentRepairFileChange> changes =
        AgentRepairTransactionStore::diff(workspaceRoot, record.baseline, record.scopes, &problem);
    if (!problem.isEmpty()) {
        // 工作区里的文件读不动或哈希算不出：盘上那份不可信，先看现场再说话。
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("integrity_failure"));
    }

    QJsonArray changeArray;
    QJsonArray settings;
    const int limit = 200;
    int previewBudget = 16000;
    int previewRedactionHits = 0;
    QString previewText;
    for (int i = 0; i < changes.size() && i < limit; ++i) {
        const AgentRepairFileChange &change = changes.at(i);
        QJsonObject item = change.toJson();
        previewText += change.relativePath + QLatin1Char('\n');
        if (previewBudget > 0 && !AgentEgressPolicy::isCredentialFileName(change.relativePath) &&
            (change.relativePath.endsWith(QStringLiteral(".json")) ||
             change.relativePath.endsWith(QStringLiteral(".txt")) ||
             change.relativePath.endsWith(QStringLiteral(".toml")) ||
             change.relativePath.endsWith(QStringLiteral(".cfg")))) {
            const QString sourcePath = QDir(AppPaths::versionDir(record.instanceId))
                                           .absoluteFilePath(change.relativePath);
            const QString targetPath = QDir(workspaceRoot).absoluteFilePath(change.relativePath);
            if (QFileInfo(sourcePath).size() <= 8192 || !QFileInfo(sourcePath).exists()) {
                const AgentRedaction::Result before =
                    AgentRedaction::redact(textPreview(sourcePath).left(2000));
                previewRedactionHits += before.hits;
                item.insert(QStringLiteral("beforePreview"), before.text);
                previewBudget -= before.text.size();
            }
            if (previewBudget > 0) {
                const AgentRedaction::Result after =
                    AgentRedaction::redact(textPreview(targetPath).left(2000));
                previewRedactionHits += after.hits;
                item.insert(QStringLiteral("afterPreview"), after.text);
                previewBudget -= after.text.size();
            }
        }
        changeArray.append(item);
    }
    for (auto it = record.settings.begin(); it != record.settings.end(); ++it) {
        settings.append(QJsonObject{{QStringLiteral("key"), it.key()},
                                    {QStringLiteral("entry"), it.value()}});
    }
    const QString summary = QCoreApplication::translate("AgentRepairToolEngine", "事务差异：%1 个文件改动，%2 个设置改动。")
                                .arg(changes.size())
                                .arg(record.settings.size());
    QJsonObject data{
        {QStringLiteral("transactionId"), record.id},
        {QStringLiteral("state"), record.state},
        {QStringLiteral("changes"), changeArray},
        {QStringLiteral("truncated"), changes.size() > limit},
        {QStringLiteral("settings"), settings},
        {QStringLiteral("verification"), record.verification},
        {QStringLiteral("evidence"),
         QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("E1")},
                                {QStringLiteral("kind"), QStringLiteral("transaction-diff")},
                                {QStringLiteral("source"), record.id},
                                {QStringLiteral("excerpt"), summary}}}},
    };

    AgentEgressPolicy::Request egressRequest;
    egressRequest.kind = AgentEgressPolicy::Kind::InstanceMetadata;
    egressRequest.content = QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact));
    egressRequest.strictMode = context.strictEgress;
    egressRequest.autoApproveReads = context.permissionMode != AgentPermissionMode::Ask;
    const AgentEgressPolicy::Result egress = AgentEgressPolicy::evaluate(egressRequest);
    AgentApprovalPolicy::Context policyContext;
    policyContext.sessionId = context.sessionId;
    policyContext.instanceId = context.instanceId;
    policyContext.strictEgress = context.strictEgress;
    policyContext.permissionMode = context.permissionMode;
    policyContext.hasEgressDecision = true;
    policyContext.egressDecision = egress.decision;
    policyContext.egressReason = egress.reason;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? Agent::ErrorKind::EgressBlocked
                               : Agent::ErrorKind::ToolError,
                           verdict.reason, QStringLiteral("permission_denied"));
    }
    const QJsonObject egressObject{
        {QStringLiteral("kind"), AgentEgressPolicy::kindKey(egressRequest.kind)},
        {QStringLiteral("decision"), AgentEgressPolicy::decisionKey(egress.decision)},
        {QStringLiteral("reason"), egress.reason},
        {QStringLiteral("redactionHits"), qMax(egress.redactionHits, previewRedactionHits)}};
    if (verdict.action == AgentApprovalPolicy::Action::AskUser) {
        Pending pending;
        pending.kind = Pending::Kind::DiffRead;
        pending.call = call;
        pending.context = context;
        pending.transactionId = record.id;
        pending.displayName = QCoreApplication::translate("AgentRepairToolEngine", "查看事务差异");
        pending.summary = summary;
        pending.preview =
            previewText.isEmpty() ? summary : AgentRedaction::preview(previewText, 4000);
        pending.backupHint = QCoreApplication::translate(
            "AgentRepairToolEngine", "不提供本会话放行，每次均需重新确认。");
        pending.egress = egressObject;
        pending.data = std::move(data);
        AgentToolResult asked = approvalRequired(pending);
        AgentApprovalPolicy::annotateApprovalReason(verdict, &asked);
        return asked;
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = summary;
    result.data = std::move(data);
    result.data.insert(QStringLiteral("egress"), egressObject);
    result.data.insert(QStringLiteral("autoReadNotice"),
                       egress.decision == AgentEgressPolicy::Decision::Auto && egress.needsNotice);
    return result;
}

AgentToolResult AgentRepairToolEngine::handleVerify(const Agent::ToolCall &call,
                                                    const AgentToolContext &context) {
    if (m_active) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "已有事务操作在运行。"),
                           QStringLiteral("transaction_conflict"));
    }
    if (m_launchHost == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "测试启动宿主未接入。"),
                           QStringLiteral("unsupported_operation"));
    }
    AgentRepairTransactionRecord record;
    QString problem;
    if (!m_store.load(call.arguments.value(QStringLiteral("transactionId")).toString(), &record,
                      &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    if (!record.active()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "事务已经结束，不能重新验证。"),
                           QStringLiteral("transaction_conflict"));
    }
    const QJsonValue keepWorkspaceValue =
        call.arguments.value(QStringLiteral("keepWorkspaceOnFailure"));
    if (!keepWorkspaceValue.isUndefined() && !keepWorkspaceValue.isNull() &&
        !keepWorkspaceValue.isBool()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentRepairToolEngine", "keepWorkspaceOnFailure 必须是布尔值。"),
                           QStringLiteral("invalid_arguments"));
    }
    const bool keepWorkspaceOnFailure = keepWorkspaceValue.toBool(false);
    AgentTestLaunchOptions options;
    if (!AgentTestLaunchToolEngine::parseOptions(call.arguments, &options, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("invalid_arguments"));
    }
    AgentApprovalPolicy::Context policyContext;
    policyContext.sessionId = context.sessionId;
    policyContext.instanceId = context.instanceId;
    policyContext.strictEgress = context.strictEgress;
    policyContext.permissionMode = context.permissionMode;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action != AgentApprovalPolicy::Action::Allow) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }
    m_store.updateState(record.id, QStringLiteral("verifying"), QString(), nullptr);
    m_active = true;
    m_activeCall = call;
    const Agent::ToolCall activeCall = call;
    const QString transactionId = record.id;
    const QString symptomKey = record.symptomKey;
    // 验证跑的是工作区里的那份实例：失败文本点名 mixin 配置时，要按**工作区** mods/ 的声明认归属。
    QString workspaceModsDir;
    {
        AgentWorkspaceStore workspaceStore;
        AgentWorkspaceRecord workspace;
        QString workspaceProblem;
        if (workspaceStore.load(record.workspaceId, &workspace, &workspaceProblem)) {
            workspaceModsDir = workspace.rootPath + QStringLiteral("/versions/") +
                               workspace.versionId + QStringLiteral("/mods");
        }
    }
    // 会话 id 跟着走：验证日志要落成这条会话能读的 artifact。
    if (m_provider != nullptr) {
        QString contextProblem;
        options.sessionId = m_provider(&contextProblem).sessionId;
    }
    const bool started = m_launchHost->startTestLaunch(
        record.instanceId, record.workspaceId, options,
        [this, activeCall, transactionId, keepWorkspaceOnFailure, workspaceModsDir, symptomKey,
         alive = m_alive](const AgentTestLaunchSummary &summary) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            if (!m_active) return;
            QJsonObject fullVerification =
                AgentTestLaunchToolEngine::summaryJson(summary, symptomKey);
            // 验证没过、但本次症状已经不在致命信号里、失败原因只剩环境噪音：结果仍按失败交付
            // （不谎报成功），只给出「可以由用户逐次确认后提交」的标记。
            const bool timedOutRun = !summary.runs.isEmpty() && summary.runs.constLast().timedOut;
            const bool overridable =
                !summary.ok && !timedOutRun &&
                !fullVerification.value(QStringLiteral("crashDetected")).toBool(false) &&
                fullVerification.value(QStringLiteral("targetSymptomResolved")).toBool(false) &&
                fullVerification.value(QStringLiteral("failureSignals")).toArray().isEmpty() &&
                fullVerification.value(QStringLiteral("milestoneReached")).toBool(false);
            fullVerification.insert(QStringLiteral("verificationOverridable"), overridable);
            const QString logTail = fullVerification.value(QStringLiteral("logTail")).toString();
            const QJsonArray evidence = fullVerification.value(QStringLiteral("evidence")).toArray();
            // 嵌套 verification 剥离 logTail 与 evidence，避免与顶层重复落盘和重复进上下文。
            QJsonObject verification = fullVerification;
            verification.remove(QStringLiteral("logTail"));
            verification.remove(QStringLiteral("evidence"));
            m_store.setVerification(transactionId, verification, nullptr);
            m_store.updateState(transactionId, summary.ok ? QStringLiteral("ready_to_commit")
                                                          : QStringLiteral("failed"),
                                summary.problem, nullptr);
            recordCaseFor(transactionId, summary.ok,
                          summary.ok ? QStringLiteral("verified")
                                     : QStringLiteral("not_verified"));
            AgentToolResult result;
            result.status = summary.ok ? AgentToolResult::Status::Ok
                                       : AgentToolResult::Status::Error;
            // 没过时把结论摆到摘要里：优先用 launchFailureFindings 的一句话原因
            // （核心库缺失 / 致命异常），再退到 loader 自己的模组解析冲突；验证通过时不把非致命日志当失败信号。
            const AgentDiagnosticProjection::ModResolutionFindings findings =
                summary.ok ? AgentDiagnosticProjection::ModResolutionFindings{}
                           : AgentDiagnosticProjection::modResolutionFindings(logTail);
            const AgentDiagnosticProjection::LaunchFailureFindings launchFindings =
                summary.ok ? AgentDiagnosticProjection::LaunchFailureFindings{}
                           : AgentDiagnosticProjection::launchFailureFindings(logTail);
            const QString failureSummary =
                summary.ok ? QString()
                           : (!verification.value(QStringLiteral("failureSummary")).toString().isEmpty()
                                  ? verification.value(QStringLiteral("failureSummary")).toString()
                                  : launchFindings.summary);
            const QJsonArray failureSignals =
                summary.ok ? QJsonArray{}
                           : (!verification.value(QStringLiteral("failureSignals")).toArray().isEmpty()
                                  ? verification.value(QStringLiteral("failureSignals")).toArray()
                                  : launchFindings.failureSignals);
            const QString lastDetail =
                summary.runs.isEmpty() ? QString() : summary.runs.constLast().detail;
            if (summary.ok) {
                result.summary = QCoreApplication::translate("AgentRepairToolEngine", "事务验证通过。");
            } else if (!failureSummary.isEmpty()) {
                result.summary = QCoreApplication::translate(
                                     "AgentRepairToolEngine", "事务验证未达到目标：%1")
                                     .arg(failureSummary);
            } else if (!findings.firstConflict().isEmpty()) {
                result.summary = QCoreApplication::translate(
                                     "AgentRepairToolEngine", "事务验证未达到目标：%1")
                                     .arg(findings.firstConflict());
            } else if (!lastDetail.isEmpty()) {
                result.summary = QCoreApplication::translate(
                                     "AgentRepairToolEngine", "事务验证未达到目标：%1")
                                     .arg(lastDetail);
            } else {
                result.summary = summary.problem.isEmpty()
                                     ? QCoreApplication::translate("AgentRepairToolEngine", "事务验证未达到目标。")
                                     : summary.problem;
            }
            // 顶层给一份能直接读的结论（`verification` 里不重复放 logTail 与 evidence）：
            // 成功时省略 logTail，失败时仅在顶层保留一份。
            result.data = QJsonObject{
                {QStringLiteral("transactionId"), transactionId},
                {QStringLiteral("verification"), verification},
                {QStringLiteral("launchId"), summary.launchId},
                {QStringLiteral("workspaceId"), summary.workspaceId},
                {QStringLiteral("success"), summary.ok},
                {QStringLiteral("milestone"),
                 verification.value(QStringLiteral("milestone"))},
                {QStringLiteral("exitCode"),
                 verification.value(QStringLiteral("exitCode"))},
                {QStringLiteral("crashDetected"),
                 verification.value(QStringLiteral("crashDetected"))},
                {QStringLiteral("crashTriggers"),
                 verification.value(QStringLiteral("crashTriggers"))},
                {QStringLiteral("testAccountMode"),
                 verification.value(QStringLiteral("testAccountMode"))},
                {QStringLiteral("preExistingCrashFiles"),
                 verification.value(QStringLiteral("preExistingCrashFiles"))},
                {QStringLiteral("failureSummary"), failureSummary},
                {QStringLiteral("failureSignals"), failureSignals},
                {QStringLiteral("nonFatalSignals"),
                 verification.value(QStringLiteral("nonFatalSignals"))},
                {QStringLiteral("targetSymptomResolved"),
                 verification.value(QStringLiteral("targetSymptomResolved"))},
                // 失败但只剩环境噪音：这次可以由用户逐次确认后提交（repair.finish allowNonFatal）。
                {QStringLiteral("verificationOverridable"), overridable},
                {QStringLiteral("logArtifactId"),
                 verification.value(QStringLiteral("logArtifactId"))},
                {QStringLiteral("modResolution"), findings.toJson()},
                {QStringLiteral("evidence"), evidence},
            };
            if (!summary.ok && !logTail.isEmpty()) {
                result.data.insert(QStringLiteral("logTail"), logTail);
            }
            if (!summary.ok && !workspaceModsDir.isEmpty()) {
                // 失败文本点名了 mixin 配置：按工作区 JAR 的声明认归属（不按文件名猜），
                // 省得模型为了「哪个模组的 mixin 挂了」去列一遍 mods/ 里的全部文件名。
                QString failureText = logTail;
                for (const QJsonValue &signal : failureSignals) {
                    failureText += QLatin1Char('\n') +
                                   signal.toObject().value(QStringLiteral("excerpt")).toString();
                }
                const AgentCrashSnapshot::Parsed parsed = AgentCrashSnapshot::parse(failureText);
                if (!parsed.mixinConfigs.isEmpty()) {
                    int skipped = 0;
                    QString mixinProblem;
                    const QList<AgentMixinOwnership::Entry> owners =
                        AgentMixinOwnership::scan(workspaceModsDir, kMixinScanMaxJars, &skipped,
                                                  &mixinProblem);
                    QJsonObject ownerJson;
                    QJsonArray unresolved;
                    for (const QString &config : parsed.mixinConfigs) {
                        const QString normalized = AgentMixinOwnership::normalizeConfig(config);
                        QString ownerModId;
                        QString ownerFile;
                        for (const AgentMixinOwnership::Entry &entry : owners) {
                            if (entry.config != normalized) continue;
                            ownerModId = entry.modId;
                            ownerFile = entry.fileName;
                            break;
                        }
                        if (ownerModId.isEmpty() && ownerFile.isEmpty()) {
                            unresolved.append(config);
                            continue;
                        }
                        ownerJson.insert(config,
                                         QJsonObject{{QStringLiteral("modId"), ownerModId},
                                                     {QStringLiteral("fileName"), ownerFile}});
                    }
                    result.data.insert(QStringLiteral("mixinOwners"), ownerJson);
                    result.data.insert(QStringLiteral("mixinConfigsUnresolved"), unresolved);
                    result.data.insert(QStringLiteral("mixinScan"),
                                       QJsonObject{{QStringLiteral("jarsSkipped"), skipped},
                                                   {QStringLiteral("problem"), mixinProblem}});
                }
            }
            if (!summary.ok) {
                result.error.kind = Agent::ErrorKind::ToolError;
                result.error.message = result.summary;
                // 验证没达标是正常业务结果：超时归 `timeout`，其余归 `verification_failed`，
                // 不再落回 `unknown`（那会把失败统计和硬错误封口一起污染）。
                const bool timedOut =
                    !summary.runs.isEmpty() && summary.runs.constLast().timedOut;
                result.data.insert(QStringLiteral("errorCode"),
                                   timedOut ? QStringLiteral("timeout")
                                            : QStringLiteral("verification_failed"));
                // 显式要求保留工作区：不自动回滚，事务落 failed，可继续在同工作区修补并重验，或用 repair.finish(rollback) 收尾。
                if (keepWorkspaceOnFailure) {
                    result.data.insert(QStringLiteral("workspaceKept"), true);
                    result.data.insert(QStringLiteral("canContinueRepair"), true);
                    result.data.insert(
                        QStringLiteral("autoRollback"),
                        QJsonObject{{QStringLiteral("skipped"), true},
                                    {QStringLiteral("reason"),
                                     QStringLiteral("keepWorkspaceOnFailure")}});
                    result.data.insert(QStringLiteral("transactionState"),
                                       QStringLiteral("failed"));
                } else if (m_autoSafe != nullptr && m_autoSafe->enabled() &&
                           m_repairHost != nullptr) {
                    // Auto-safe（D12）：验证失败自动回滚，把回滚结果并进验证结果再交付。
                    // 回滚在飞的这段时间 `m_active` 保持为真（不能再开第二个事务操作），
                    // `m_autoRollbackActive` 记下这一段：`cancelPending()` 这时不能再对同一
                    // toolCallId 补一条取消结果，回滚收尾时那一条合并结果才是这一发的唯一结果。
                    m_autoRollbackActive = true;
                    m_autoRollbackBase = result;
                    m_autoRollbackCall = activeCall;
                    QString rollbackProblem;
                    const bool started = m_repairHost->finishTransaction(
                        transactionId, false,
                        [this, alive = m_alive](const AgentRepairFinishResult &finish) {
                            if (!alive->load()) return;  // 引擎已随关窗销毁
                            AgentToolResult merged = m_autoRollbackBase;
                            merged.data.insert(
                                QStringLiteral("autoRollback"),
                                QJsonObject{{QStringLiteral("ok"), finish.ok},
                                            {QStringLiteral("transactionId"), finish.transactionId},
                                            {QStringLiteral("problem"), finish.problem}});
                            merged.data.insert(
                                QStringLiteral("transactionState"),
                                finish.ok ? QStringLiteral("rolled_back") : QStringLiteral("failed"));
                            merged.summary +=
                                finish.ok ? QCoreApplication::translate("AgentRepairToolEngine", "已自动回滚事务工作区。")
                                          : QCoreApplication::translate("AgentRepairToolEngine", "自动回滚失败，已保留工作区。");
                            const Agent::ToolCall call = m_autoRollbackCall;
                            deliver(call, merged);
                        },
                        &rollbackProblem);
                    if (!started) {
                        AgentToolResult merged = m_autoRollbackBase;
                        merged.data.insert(
                            QStringLiteral("autoRollback"),
                            QJsonObject{{QStringLiteral("ok"), false},
                                        {QStringLiteral("problem"), rollbackProblem}});
                        merged.summary +=
                            QCoreApplication::translate("AgentRepairToolEngine",
                                                        "自动回滚未能开始：%1")
                                .arg(rollbackProblem);
                        const Agent::ToolCall call = m_autoRollbackCall;
                        deliver(call, merged);
                    }
                    return;
                }
            }
            deliver(activeCall, result);
        },
        &problem);
    if (!started) {
        m_active = false;
        m_activeCall = {};
        m_store.updateState(transactionId, QStringLiteral("failed"), problem, nullptr);
        // 测试启动没能开始（宿主忙、实例在跑、实例目录不在）：先把状态理顺再来。
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty() ? QCoreApplication::translate("AgentRepairToolEngine", "测试启动未能开始。") : problem,
                           QStringLiteral("missing_required_context"));
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentRepairToolEngine", "事务验证已开始，等待里程碑或超时…");
    return result;
}

AgentToolResult AgentRepairToolEngine::handleFinish(const Agent::ToolCall &call,
                                                    const AgentToolContext &context) {
    if (m_active) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "已有事务操作在运行。"),
                           QStringLiteral("transaction_conflict"));
    }
    if (m_repairHost == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "修复事务宿主未接入。"),
                           QStringLiteral("unsupported_operation"));
    }
    AgentRepairTransactionRecord record;
    QString problem;
    if (!m_store.load(call.arguments.value(QStringLiteral("transactionId")).toString(), &record,
                      &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    if (!record.active()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "事务已经结束。"),
                           QStringLiteral("transaction_conflict"));
    }
    const QString action = call.arguments.value(QStringLiteral("action")).toString();
    if (action == QStringLiteral("commit")) {
        const bool verified = record.verification.value(QStringLiteral("ok")).toBool();
        const bool overridable =
            record.verification.value(QStringLiteral("verificationOverridable")).toBool(false);
        const bool allowNonFatal = call.arguments.value(QStringLiteral("allowNonFatal")).toBool(false);
        const bool nonFatalCommit = !verified && allowNonFatal && overridable;
        if (!verified && !nonFatalCommit) {
            // 没验证过的事务不能提交：先 repair.verify，别靠"应该没事"。
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentRepairToolEngine", "事务尚未通过验证，无法提交。"),
                               QStringLiteral("transaction_conflict"));
        }
        AgentApprovalPolicy::Context policyContext;
        policyContext.sessionId = context.sessionId;
        policyContext.instanceId = context.instanceId;
        policyContext.strictEgress = context.strictEgress;
        const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                               QStringLiteral("permission_denied"));
        }
        Pending pending;
        pending.kind = Pending::Kind::FinishCommit;
        pending.call = call;
        pending.context = context;
        pending.transactionId = record.id;
        pending.nonFatalCommit = nonFatalCommit;
        pending.displayName = QCoreApplication::translate("AgentRepairToolEngine", "提交修复事务");
        pending.summary = QCoreApplication::translate("AgentRepairToolEngine", "把事务差异提交到原实例；提交前逐个核对基线哈希。");
        pending.preview = QCoreApplication::translate("AgentRepairToolEngine", "先备份原文件，再原子替换；失败自动回滚。");
        if (nonFatalCommit) {
            // 这一张不归计划批准与 Auto-safe 替点「允许」：验证没过，用户自己点头才算数。
            pending.requiresUserConfirm = true;
            pending.summary = QCoreApplication::translate("AgentRepairToolEngine", "验证未通过（仅剩环境噪音），仍要提交事务。");
            const QJsonArray noise =
                record.verification.value(QStringLiteral("nonFatalSignals")).toArray();
            QStringList headlines;
            for (const QJsonValue &value : noise) {
                headlines.append(value.toObject().value(QStringLiteral("headline")).toString());
            }
            pending.preview =
                QCoreApplication::translate("AgentRepairToolEngine",
                                            "本次症状已不在失败信号中；其余信号：%1")
                    .arg(headlines.isEmpty()
                             ? QCoreApplication::translate("AgentRepairToolEngine", "无致命信号")
                             : headlines.join(
                                   QCoreApplication::translate("AgentRepairToolEngine", "；")));
        }
        return approvalRequired(pending);
    }
    if (action != QStringLiteral("rollback")) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentRepairToolEngine", "action 只支持 commit/rollback。"),
                           QStringLiteral("invalid_arguments"));
    }
    AgentApprovalPolicy::Context policyContext;
    policyContext.sessionId = context.sessionId;
    policyContext.instanceId = context.instanceId;
    policyContext.strictEgress = context.strictEgress;
    policyContext.permissionMode = context.permissionMode;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action != AgentApprovalPolicy::Action::Allow) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }

    m_active = true;
    m_activeCall = call;
    const Agent::ToolCall activeCall = call;
    const QString transactionId = record.id;
    const bool started = m_repairHost->finishTransaction(
        transactionId, false,
        [this, activeCall, transactionId, alive = m_alive](
            const AgentRepairFinishResult &finish) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            if (!m_active) return;
            AgentToolResult result;
            result.status = finish.ok ? AgentToolResult::Status::Ok : AgentToolResult::Status::Error;
            result.summary = finish.ok ? QCoreApplication::translate("AgentRepairToolEngine", "事务已回滚。")
                                       : (finish.problem.isEmpty() ? QCoreApplication::translate("AgentRepairToolEngine", "事务回滚失败。")
                                                                   : finish.problem);
            result.data = QJsonObject{{QStringLiteral("transactionId"), transactionId},
                                      {QStringLiteral("committed"), finish.committed},
                                      {QStringLiteral("changedFiles"), QJsonArray::fromStringList(finish.changedFiles)},
                                      {QStringLiteral("backupIds"), QJsonArray::fromStringList(finish.backupIds)}};
            if (!finish.ok) {
                result.error.kind = Agent::ErrorKind::ToolError;
                result.error.message = result.summary;
                // 回滚没能把文件还原：现场不可信，先看事务状态再把文件修回来。
                result.data.insert(QStringLiteral("errorCode"),
                                   QStringLiteral("integrity_failure"));
            }
            recordCaseFor(transactionId, finish.ok, QStringLiteral("rolled_back"));
            deliver(activeCall, result);
        },
        &problem);
    if (!started) {
        m_active = false;
        m_activeCall = {};
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty() ? QCoreApplication::translate("AgentRepairToolEngine", "事务回滚未能开始。") : problem,
                           QStringLiteral("missing_required_context"));
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentRepairToolEngine", "事务回滚已开始…");
    return result;
}

AgentToolResult AgentRepairToolEngine::handleRecover(const Agent::ToolCall &call,
                                                     const AgentToolContext &context) {
    if (m_active) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "已有事务操作在运行。"),
                           QStringLiteral("transaction_conflict"));
    }
    AgentRepairTransactionRecord record;
    QString problem;
    if (!m_store.load(call.arguments.value(QStringLiteral("transactionId")).toString(), &record,
                      &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    if (!record.active()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentRepairToolEngine", "事务已经结束，不需要恢复。"),
                           QStringLiteral("transaction_conflict"));
    }
    if (!context.instanceId.isEmpty() && record.instanceId != context.instanceId) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentRepairToolEngine", "该事务属于另一个实例。"),
                           QStringLiteral("transaction_conflict"));
    }
    const QString action = call.arguments.value(QStringLiteral("action")).toString();
    if (action != QStringLiteral("rollback") && action != QStringLiteral("adopt")) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentRepairToolEngine", "action 只支持 rollback/adopt。"),
                           QStringLiteral("invalid_arguments"));
    }
    AgentApprovalPolicy::Context policyContext;
    policyContext.sessionId = context.sessionId;
    policyContext.instanceId = context.instanceId;
    policyContext.strictEgress = context.strictEgress;
    policyContext.permissionMode = context.permissionMode;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action != AgentApprovalPolicy::Action::Allow) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }

    if (action == QStringLiteral("adopt")) {
        // 认领：只把事务绑到当前会话（原实例与工作区一个字节都不碰），之后按普通活动事务接着做。
        record.sessionId = context.sessionId;
        record.sessionTitle = context.sessionTitle;
        if (!m_store.save(record, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem,
                               QStringLiteral("integrity_failure"));
        }
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QCoreApplication::translate("AgentRepairToolEngine", "事务已绑定到当前会话（状态 %1）。")
                             .arg(record.state);
        result.data = QJsonObject{{QStringLiteral("transactionId"), record.id},
                                  {QStringLiteral("workspaceId"), record.workspaceId},
                                  {QStringLiteral("state"), record.state},
                                  {QStringLiteral("adopted"), true},
                                  {QStringLiteral("activeTransaction"),
                                   activeTransactionJson(record, context)}};
        return result;
    }

    if (!isDraftTransaction(record)) {
        // 已进入提交阶段或有原件备份：不能在这里直接关掉，走正常的 repair.finish rollback。
        AgentToolResult refused = errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentRepairToolEngine", "该事务已进入提交阶段或存在原文件备份，无法直接结束；请使用 repair.finish rollback。"),
            QStringLiteral("transaction_conflict"));
        refused.data.insert(QStringLiteral("suggestedAction"), QStringLiteral("repair.finish"));
        refused.data.insert(QStringLiteral("activeTransaction"),
                            activeTransactionJson(record, context));
        return refused;
    }
    if (m_repairHost == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "修复事务宿主未接入。"),
                           QStringLiteral("unsupported_operation"));
    }

    m_active = true;
    m_activeCall = call;
    const Agent::ToolCall activeCall = call;
    const QString transactionId = record.id;
    const bool started = m_repairHost->finishTransaction(
        transactionId, false,
        [this, activeCall, transactionId, alive = m_alive](
            const AgentRepairFinishResult &finish) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            if (!m_active) return;
            AgentToolResult result;
            result.status = finish.ok ? AgentToolResult::Status::Ok
                                      : AgentToolResult::Status::Error;
            result.summary = finish.ok
                                 ? QCoreApplication::translate("AgentRepairToolEngine", "遗留事务已结束。")
                                 : (finish.problem.isEmpty()
                                        ? QCoreApplication::translate("AgentRepairToolEngine", "遗留事务未能结束。")
                                        : finish.problem);
            result.data = QJsonObject{
                {QStringLiteral("transactionId"), transactionId},
                {QStringLiteral("committed"), finish.committed},
                {QStringLiteral("recovered"), finish.ok},
                {QStringLiteral("changedFiles"),
                 QJsonArray::fromStringList(finish.changedFiles)}};
            if (!finish.ok) {
                result.error.kind = Agent::ErrorKind::ToolError;
                result.error.message = result.summary;
                result.data.insert(QStringLiteral("errorCode"),
                                   QStringLiteral("integrity_failure"));
            }
            deliver(activeCall, result);
        },
        &problem);
    if (!started) {
        m_active = false;
        m_activeCall = {};
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty() ? QCoreApplication::translate("AgentRepairToolEngine", "遗留事务的结束操作未能开始。") : problem,
                           QStringLiteral("missing_required_context"));
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentRepairToolEngine", "正在结束遗留事务…");
    return result;
}

AgentToolResult AgentRepairToolEngine::handleStatus(const Agent::ToolCall &call,
                                                    const AgentToolContext &context) {
    Q_UNUSED(call);
    QList<AgentRepairTransactionRecord> records;
    QString problem;
    if (!m_store.list(&records, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    AgentApprovalPolicy::Context policyContext;
    policyContext.sessionId = context.sessionId;
    policyContext.instanceId = context.instanceId;
    policyContext.strictEgress = context.strictEgress;
    policyContext.permissionMode = context.permissionMode;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action != AgentApprovalPolicy::Action::Allow) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }
    QJsonArray array;
    int active = 0;
    for (int i = 0; i < records.size() && i < 200; ++i) {
        const auto &record = records.at(i);
        // 「活动」说的是占着实例的那几条：准备工作区就失败、没记下基线的不算，
        // 模型不必先去回滚它们才能重开一个事务。
        if (record.blocksInstance()) ++active;
        array.append(QJsonObject{
            {QStringLiteral("transactionId"), record.id},
            {QStringLiteral("instanceId"), record.instanceId},
            {QStringLiteral("workspaceId"), record.workspaceId},
            {QStringLiteral("state"), record.state},
            {QStringLiteral("scopes"), QJsonArray::fromStringList(record.scopes)},
            {QStringLiteral("verificationOk"), record.verification.value(QStringLiteral("ok")).toBool()},
            {QStringLiteral("scopeBytes"), record.scopeBytes},
            {QStringLiteral("budgetBytes"), record.budgetBytes},
            {QStringLiteral("grantedBy"), record.grantedBy},
            {QStringLiteral("problem"), record.problem},
            {QStringLiteral("updatedAt"), record.updatedAt.toString(Qt::ISODate)},
        });
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = QCoreApplication::translate("AgentRepairToolEngine", "事务 %1 个，其中活动 %2 个。").arg(records.size()).arg(active);
    result.data = QJsonObject{{QStringLiteral("count"), records.size()},
                              {QStringLiteral("active"), active},
                              {QStringLiteral("transactions"), array}};
    return result;
}

AgentToolResult AgentRepairToolEngine::resolveApproval(const QString &approvalId, bool approved) {
    if (!m_pending.contains(approvalId)) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentRepairToolEngine", "审批请求已失效。"),
                           QStringLiteral("transaction_conflict"));
    }
    const Pending pending = m_pending.take(approvalId);
    if (!approved) {
        AgentToolResult result = errorResult(Agent::ErrorKind::ApprovalDenied,
                                             QCoreApplication::translate("AgentRepairToolEngine", "用户拒绝了本次事务操作。"));
        result.data = QJsonObject{{QStringLiteral("denied"), true},
                                  {QStringLiteral("errorCode"),
                                   QStringLiteral("permission_denied")}};
        return result;
    }
    if (pending.kind == Pending::Kind::DiffRead) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = pending.summary;
        result.data = pending.data;
        result.data.insert(QStringLiteral("egress"), pending.egress);
        result.data.insert(QStringLiteral("autoReadNotice"), false);
        return result;
    }
    if (pending.kind == Pending::Kind::Begin) {
        m_active = true;
        m_activeCall = pending.call;
        const Agent::ToolCall activeCall = pending.call;
        QString problem;
        const QString symptomKey = pending.symptomKey;
        // 这张卡是预算确认卡时，放行就等于用户已经对超上限的预算点过头。
        AgentRepairBudgetRequest budget = pending.budget;
        budget.userConfirmed = pending.requiresBudgetConfirm;
        budget.sessionId = pending.context.sessionId;
        budget.sessionTitle = pending.context.sessionTitle;
        // 先记下「后台正在建工作区」：取消时靠它通知宿主撤掉这一趟拷贝。
        m_beginActive = true;
        const bool started = m_repairHost->beginTransaction(
            pending.context.instanceId, pending.scopes, budget,
            [this, activeCall, symptomKey, sessionId = pending.context.sessionId,
             sessionTitle = pending.context.sessionTitle,
             alive = m_alive](const AgentRepairBeginResult &begin) {
                if (!alive->load()) return;  // 引擎已随关窗销毁
                if (!m_active) return;
                if (!begin.transactionId.isEmpty()) {
                    // 会话写进事务记录（失败/取消的事务也绑会话，删会话时一并清理）：
                    // 提交时那份「修复前备份」也靠它标明来自哪次会话。
                    AgentRepairTransactionRecord created;
                    if (m_store.load(begin.transactionId, &created, nullptr)) {
                        if (begin.ok && !symptomKey.isEmpty()) created.symptomKey = symptomKey;
                        if (!sessionId.isEmpty()) created.sessionId = sessionId;
                        if (!sessionTitle.isEmpty()) created.sessionTitle = sessionTitle;
                        m_store.save(created, nullptr);
                    }
                }
                AgentToolResult result;
                result.status = begin.ok ? AgentToolResult::Status::Ok
                                         : AgentToolResult::Status::Error;
                result.summary = begin.ok
                                     ? QCoreApplication::translate("AgentRepairToolEngine", "事务已创建。")
                                     : (begin.problem.isEmpty() ? QCoreApplication::translate("AgentRepairToolEngine", "事务未能创建。")
                                                                : begin.problem);
                result.data = QJsonObject{{QStringLiteral("transactionId"), begin.transactionId},
                                          {QStringLiteral("workspaceId"), begin.workspaceId},
                                          {QStringLiteral("baselineBytes"), begin.baselineBytes},
                                          {QStringLiteral("scopeBytes"), begin.scopeBytes},
                                          {QStringLiteral("budgetBytes"), begin.budgetBytes},
                                          {QStringLiteral("grantedBy"), begin.grantedBy},
                                          {QStringLiteral("autoCeilingBytes"),
                                           AgentRepairBudget::kAutoCeilingBytes}};
                if (!begin.ok) {
                    result.error.kind = Agent::ErrorKind::ToolError;
                    result.error.message = result.summary;
                    // 预算不够、磁盘空间不够与「现场不可信」不是一回事：前两种改参数或腾空间
                    // 就能再来，只有复制失败/基线读不动才归完整性失败。
                    result.data.insert(QStringLiteral("errorCode"),
                                       begin.errorCode.isEmpty()
                                           ? QStringLiteral("integrity_failure")
                                           : begin.errorCode);
                }
                deliver(activeCall, result);
            },
            &problem);
        if (!started) {
            m_active = false;
            m_activeCall = {};
            m_beginActive = false;
            return errorResult(Agent::ErrorKind::ToolError,
                               problem.isEmpty() ? QCoreApplication::translate("AgentRepairToolEngine", "事务未能开始。") : problem,
                               QStringLiteral("missing_required_context"));
        }
        AgentToolResult result;
        result.status = AgentToolResult::Status::Pending;
        result.summary = QCoreApplication::translate("AgentRepairToolEngine", "正在复制工作区、记录基线…");
        return result;
    }

    m_active = true;
    m_activeCall = pending.call;
    const Agent::ToolCall activeCall = pending.call;
    const QString transactionId = pending.transactionId;
    const bool nonFatalCommit = pending.nonFatalCommit;
    QString problem;
    // 宿主那一侧的提交闸只认 `verification.ok` 或这条标记；放行之后才写，拒绝的卡不留痕。
    // 提交没开始或没成时把它抹掉：盘上不留一张「可以绕过验证」的标记，下一次提交仍要重新过闸。
    const auto setAllowNonFatal = [this, transactionId](bool allowed) {
        AgentRepairTransactionRecord stamped;
        if (!m_store.load(transactionId, &stamped, nullptr)) return;
        QJsonObject verification = stamped.verification;
        if (allowed) {
            verification.insert(QStringLiteral("allowNonFatalCommit"), true);
        } else {
            verification.remove(QStringLiteral("allowNonFatalCommit"));
        }
        stamped.verification = verification;
        m_store.save(stamped, nullptr);
    };
    if (nonFatalCommit) setAllowNonFatal(true);
    // 提交一旦开始就在写原实例：置上 committing()，停止/删会话/关窗都拒在这一段之外（#498）。
    m_committing = true;
    const bool started = m_repairHost->finishTransaction(
        transactionId, true,
        [this, activeCall, transactionId, nonFatalCommit, setAllowNonFatal,
         alive = m_alive](const AgentRepairFinishResult &finish) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            if (!m_active) return;
            if (nonFatalCommit) {
                // 事后可查：这次提交是带非致命信号放行的，信号明细原样留在 verification 里。
                AgentRepairTransactionRecord updated;
                if (m_store.load(transactionId, &updated, nullptr)) {
                    QJsonObject verification = updated.verification;
                    verification.insert(QStringLiteral("committedWithNonFatal"), finish.ok);
                    updated.verification = verification;
                    m_store.save(updated, nullptr);
                }
                // 提交没成：绕过验证的那条标记不留到下一次。
                if (!finish.ok) setAllowNonFatal(false);
            }
            AgentToolResult result;
            result.status = finish.ok ? AgentToolResult::Status::Ok : AgentToolResult::Status::Error;
            result.summary = finish.ok
                ? (finish.backupIds.isEmpty()
                       // 没有备份（空差异、只改设置之外的场景）就别提备份。
                       ? QCoreApplication::translate("AgentRepairToolEngine", "修复已应用。")
                       : QCoreApplication::translate(
                             "AgentRepairToolEngine",
                             "修复已应用。修复前的原文件已备份，可在实例设置「备份与操作」页的"
                             "「从快照恢复…」中还原，也可以让智能体撤销这次修复。"))
                : (finish.problem.isEmpty()
                       ? QCoreApplication::translate("AgentRepairToolEngine", "事务提交失败。")
                       : finish.problem);
            result.data = QJsonObject{{QStringLiteral("transactionId"), transactionId},
                                      {QStringLiteral("committed"), finish.committed},
                                      {QStringLiteral("changedFiles"), QJsonArray::fromStringList(finish.changedFiles)},
                                      {QStringLiteral("backupIds"), QJsonArray::fromStringList(finish.backupIds)}};
            if (nonFatalCommit) {
                result.data.insert(QStringLiteral("committedWithNonFatal"), finish.ok);
            }
            if (!finish.backupIds.isEmpty()) {
                // 玩家说「撤销刚才的修复」时模型直接拿它调 backup.restore。
                result.data.insert(QStringLiteral("backupId"), finish.backupIds.constFirst());
            }
            if (!finish.ok) {
                result.error.kind = Agent::ErrorKind::ToolError;
                result.error.message = result.summary;
                // 提交没成：差异没能完整落盘，现场不可信，先看事务状态与备份。
                result.data.insert(QStringLiteral("errorCode"),
                                   QStringLiteral("integrity_failure"));
            }
            recordCaseFor(transactionId, finish.ok && finish.committed,
                          finish.ok ? QStringLiteral("committed")
                                    : QStringLiteral("commit_failed"));
            deliver(activeCall, result);
        },
        &problem);
    if (!started) {
        m_active = false;
        m_activeCall = {};
        m_committing = false;
        if (nonFatalCommit) setAllowNonFatal(false);
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty() ? QCoreApplication::translate("AgentRepairToolEngine", "事务提交未能开始。") : problem,
                           QStringLiteral("missing_required_context"));
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentRepairToolEngine", "正在提交事务、备份原文件…");
    return result;
}

void AgentRepairToolEngine::recordCaseFor(const QString &transactionId, bool verified,
                                          const QString &outcome) {
    AgentRepairCase::Store cases;
    if (!cases.enabled()) return;  // 默认关闭：不落盘、不读盘
    AgentRepairTransactionRecord record;
    if (!m_store.load(transactionId, &record, nullptr)) return;
    QString signature = record.symptomKey;
    if (!AgentRepairCase::validSignature(signature)) {
        signature = AgentRepairCase::repairSignature(record.scopes);
    }
    if (!AgentRepairCase::validSignature(signature)) return;

    // 提交/回滚只改结果；动作标签在验证那一步已经记进事务日志。
    if (outcome != QStringLiteral("verified") && outcome != QStringLiteral("not_verified")) {
        cases.markOutcome(signature, record.actions, outcome, nullptr);
        return;
    }

    QStringList files;
    QStringList actions;
    for (const QString &scope : record.scopes) actions.append(QStringLiteral("scope:") + scope);
    for (const QString &key : record.settings.keys()) {
        actions.append(QStringLiteral("setting:") + key);
    }
    AgentWorkspaceStore workspaceStore;
    AgentWorkspaceRecord workspace;
    QString problem;
    if (workspaceStore.load(record.workspaceId, &workspace, &problem)) {
        const QString workspaceRoot =
            workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId;
        const QList<AgentRepairFileChange> changes = AgentRepairTransactionStore::diff(
            workspaceRoot, record.baseline, record.scopes, &problem);
        for (const AgentRepairFileChange &change : changes) {
            files.append(change.relativePath);
            actions.append(QStringLiteral("file:") + caseChangeClass(change));
        }
    }
    actions.removeDuplicates();

    AgentRepairTransactionRecord updated;
    if (m_store.load(transactionId, &updated, nullptr)) {
        updated.symptomKey = signature;
        updated.actions = actions.mid(0, AgentRepairCase::maxActions());
        m_store.save(updated, nullptr);
    }

    AgentRepairCase::Case item;
    item.signature = signature;
    item.actions = updated.actions.isEmpty() ? actions : updated.actions;
    item.files = files;
    item.outcome = outcome;
    item.verified = verified;
    item.attempts = 1;
    item.successes = verified ? 1 : 0;
    cases.record(item, nullptr);
}

void AgentRepairToolEngine::cancelPending() {
    m_pending.clear();
    // 提交正在写原实例：拒绝取消，等提交落定后照常交结果（#498）。强杀会留下半份事务。
    // 自动回滚在飞：验证结果与回滚结果已经并成一条，回滚收尾时交付一次（`deliver()`）。
    // 这时再发一条取消就是同一 toolCallId 的第二个结果，模型与账本各记一次。
    // 宿主那边的回滚停不下来，这里只把待审批的卡清掉。
    if (m_committing || m_autoRollbackActive) return;
    const Agent::ToolCall call = m_activeCall;
    const bool wasActive = m_active;
    const bool beginInFlight = m_beginActive;
    m_active = false;
    m_activeCall = {};
    m_beginActive = false;
    // 后台还在复制工作区/记基线：通知宿主撤掉这一趟，否则它收尾时会把事务记成 ready，
    // 盘上留下一个没人管的孤儿事务。
    if (wasActive && beginInFlight && m_repairHost != nullptr) m_repairHost->cancelBegin();
    if (m_sink && !call.name.isEmpty()) {
        AgentToolResult result = errorResult(Agent::ErrorKind::Cancelled,
                                             QCoreApplication::translate("AgentRepairToolEngine", "本次事务操作已取消。"));
        m_sink(call, result);
    }
}
