/**
 * @file AgentAutoSafe.cpp
 * @brief Auto-safe 授权判定与审计（见 .hpp）。
 */

#include "AgentAutoSafe.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QSaveFile>

namespace {

QString argumentText(const Agent::ToolCall &call, const char *key) {
    return call.arguments.value(QLatin1String(key)).toString().trimmed();
}

/// 目标摘要（审计里只看相对路径/键名/文件名，不含本机目录）。
QString targetOf(const Agent::ToolCall &call) {
    const QString name = AgentToolRegistry::internalName(call.name);
    if (name == QStringLiteral("fs.write")) return argumentText(call, "path");
    if (name == QStringLiteral("settings.set")) return argumentText(call, "key");
    if (name == QStringLiteral("mods.setEnabled") || name == QStringLiteral("mods.remove")) {
        return argumentText(call, "fileName");
    }
    if (name == QStringLiteral("mods.installFix")) {
        const QString projectId = argumentText(call, "projectId");
        if (!projectId.isEmpty()) return projectId;
        QStringList ids;
        for (const QJsonValue &item : call.arguments.value(QStringLiteral("targets")).toArray()) {
            const QString id = item.toObject().value(QStringLiteral("projectId")).toString().trimmed();
            if (!id.isEmpty()) ids.append(id);
            if (ids.size() >= 3) break;
        }
        return ids.join(QLatin1Char(','));
    }
    if (name == QStringLiteral("instance.testLaunch") || name == QStringLiteral("repair.verify") ||
        name == QStringLiteral("mods.bisect")) {
        return QStringLiteral("launch");
    }
    if (name.startsWith(QStringLiteral("repair."))) {
        return argumentText(call, "transactionId");
    }
    return QString();
}

}  // namespace

namespace AgentAutoSafe {

QString Authorizer::decisionName(Decision decision) {
    switch (decision) {
    case Decision::Allow: return QStringLiteral("allow");
    case Decision::RequireApproval: return QStringLiteral("require");
    case Decision::Deny: return QStringLiteral("deny");
    }
    return QStringLiteral("require");
}

void Authorizer::enable(const QString &instanceId, const QString &sessionId,
                        const QDateTime &now, const Limits &limits) {
    m_enabled = true;
    m_instanceId = instanceId;
    m_sessionId = sessionId;
    m_transactionId.clear();
    m_workspaceId.clear();
    m_launches = 0;
    m_operations = QJsonArray{};
    m_verification = QJsonObject{};
    m_notes.clear();
    m_finishedAudit = QJsonObject{};
    m_limits.maxMinutes = qMax(0, limits.maxMinutes);
    m_limits.maxLaunches = qMax(0, limits.maxLaunches);
    m_startedAt = now;
    m_expiresAt = QDateTime();  // 不再有时效
}

bool Authorizer::adoptSession(const QString &sessionId) {
    // 只认领一次：没有会话时先打开的开关，第一条消息补建出会话之后绑到它上面。
    // 已经有会话的授权不换绑 —— 那属于「换会话」，由 `revalidate()` 当场作废。
    if (!m_enabled || !m_sessionId.isEmpty() || sessionId.isEmpty()) return false;
    m_sessionId = sessionId;
    return true;
}

bool Authorizer::adoptInstance(const QString &instanceId) {
    if (!m_enabled || !m_instanceId.isEmpty() || instanceId.isEmpty()) return false;
    m_instanceId = instanceId;
    return true;
}

void Authorizer::disable(const QDateTime &now, const QString &reason) {
    Q_UNUSED(now);
    if (!reason.isEmpty()) note(reason);
    m_enabled = false;
}

bool Authorizer::expired(const QDateTime &now) const {
    Q_UNUSED(now);
    // 开多久都算有效（2026-11-27 产品确认：去掉 60 分钟上限）。
    return false;
}

bool Authorizer::revalidate(const QString &sessionId, const QString &instanceId) {
    if (!m_enabled) return false;
    // 会话必须字面相等：没有会话时开的那份授权（sessionId 为空）在第一次带会话的调用上就
    // 失效，要延续它只能先在 `onSend` 里 `adoptSession()`。
    if (m_sessionId != sessionId) {
        disable(QDateTime::currentDateTimeUtc(), QStringLiteral("session-changed"));  // i18n-ignore
        return false;
    }
    if (!m_instanceId.isEmpty() && m_instanceId != instanceId) {
        disable(QDateTime::currentDateTimeUtc(), QStringLiteral("instance-changed"));  // i18n-ignore
        return false;
    }
    return true;
}

bool Authorizer::matchesInstance(const QString &instanceId) const {
    return m_enabled && !m_instanceId.isEmpty() && m_instanceId == instanceId;
}

void Authorizer::note(const QString &text) {
    if (text.isEmpty() || m_notes.contains(text)) return;
    m_notes.append(text);
}

void Authorizer::bindTransaction(const QString &transactionId, const QString &workspaceId) {
    if (m_transactionId != transactionId) {
        // 换绑另一笔事务（含收尾之后回空）：上一笔的审计已经写完，记帐从新的一笔重来。
        m_operations = QJsonArray{};
        m_verification = QJsonObject{};
        m_notes.clear();
        m_finishedAudit = QJsonObject{};
        m_launches = 0;
        m_transactionId = transactionId;
    }
    m_workspaceId = workspaceId;
}

void Authorizer::noteVerification(const QJsonObject &verification) {
    QJsonObject slim = verification;
    slim.remove(QStringLiteral("logTail"));
    slim.remove(QStringLiteral("evidence"));
    if (slim.contains(QStringLiteral("runs"))) {
        QJsonArray runs;
        for (const QJsonValue &item : slim.value(QStringLiteral("runs")).toArray()) {
            QJsonObject run = item.toObject();
            run.remove(QStringLiteral("logTail"));
            runs.append(run);
        }
        slim.insert(QStringLiteral("runs"), runs);
    }
    m_verification = slim;
}

Decision Authorizer::authorize(const Agent::ToolCall &call, const QDateTime &now,
                               QString *reason, int *launchCount) const {
    Q_UNUSED(now);  // 不再按时效判定；保留这个参数是为了以后要加别的时效条件时不改签名
    if (launchCount != nullptr) *launchCount = 0;
    const auto require = [reason](const QString &text) {
        if (reason != nullptr) *reason = text;
        return Decision::RequireApproval;
    };
    const auto deny = [reason](const QString &text) {
        if (reason != nullptr) *reason = text;
        return Decision::Deny;
    };
    if (!m_enabled) return require(QCoreApplication::translate("AgentAutoSafe", "Auto-safe 未开启"));
    const AgentToolSpec spec = AgentToolRegistry::find(call.name);
    // 只读 repair.*（repair.diff / repair.status）不进 Auto-safe：与 applyAutoSafe()
    // 只处理写/破坏/命令类工具一致。
    const bool eligible = spec.risk == AgentRisk::Write || spec.risk == AgentRisk::Destructive ||
                          spec.risk == AgentRisk::Command;
    if (!eligible) {
        return require(QCoreApplication::translate("AgentAutoSafe",
                                                   "工具 %1 不在 Auto-safe 的授权类型里")
                           .arg(AgentToolRegistry::internalName(call.name)));
    }

    // 授权判定收拢到统一入口；这里只补 Auto-safe 自己的状态，并保留原签名供审计与测试使用。
    AgentApprovalPolicy::Context context;
    context.permissionMode = AgentPermissionMode::Auto;
    context.autoSafeEnabled = true;
    context.autoSafeWorkspaceId = m_workspaceId;
    context.modHostAvailable = true;
    context.checkPreconditions = false;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, context);
    if (launchCount != nullptr) *launchCount = verdict.autoSafeLaunches;
    if (verdict.action == AgentApprovalPolicy::Action::Allow) return Decision::Allow;
    if (verdict.action == AgentApprovalPolicy::Action::Block) return deny(verdict.reason);
    if (!verdict.reason.isEmpty()) return require(verdict.reason);
    return require(QCoreApplication::translate("AgentAutoSafe",
                                               "工具 %1 不在 Auto-safe 的授权类型里")
                       .arg(AgentToolRegistry::internalName(call.name)));
}

void Authorizer::record(const Agent::ToolCall &call, const AgentToolResult &result, int launches,
                        const QDateTime &now) {
    if (launches > 0) m_launches += launches;
    QJsonObject operation{{QStringLiteral("at"), now.toString(Qt::ISODate)},
                          {QStringLiteral("tool"), AgentToolRegistry::internalName(call.name)},
                          {QStringLiteral("target"), targetOf(call)},
                          {QStringLiteral("status"),
                           result.status == AgentToolResult::Status::Ok ? QStringLiteral("ok")
                           : result.status == AgentToolResult::Status::Pending
                               ? QStringLiteral("pending")
                               : QStringLiteral("error")},
                          {QStringLiteral("summary"), result.summary.left(300)}};
    if (launches > 0) operation.insert(QStringLiteral("launches"), launches);
    m_operations.append(operation);
}

QJsonObject Authorizer::scopeJson() const {
    return QJsonObject{
        {QStringLiteral("instanceId"), m_instanceId},
        {QStringLiteral("transactionId"), m_transactionId},
        {QStringLiteral("workspaceId"), m_workspaceId},
        {QStringLiteral("maxMinutes"), m_limits.maxMinutes},
        {QStringLiteral("maxLaunches"), m_limits.maxLaunches},
        {QStringLiteral("startedAt"), m_startedAt.toString(Qt::ISODate)}};
}

QJsonObject Authorizer::audit() const {
    if (!m_finishedAudit.isEmpty()) return m_finishedAudit;
    return QJsonObject{
        {QStringLiteral("schema"), 1},
        {QStringLiteral("sessionId"), m_sessionId},
        {QStringLiteral("scope"), scopeJson()},
        {QStringLiteral("launches"), m_launches},
        {QStringLiteral("operations"), m_operations},
        {QStringLiteral("verification"), m_verification},
        {QStringLiteral("notes"), QJsonArray::fromStringList(m_notes)},
        {QStringLiteral("state"), m_transactionId.isEmpty() ? QStringLiteral("no-transaction")
                                                            : QStringLiteral("active")}};
}

QJsonObject Authorizer::finish(const QString &finalState, const QString &rollbackResult,
                               const QDateTime &now) {
    if (!m_finishedAudit.isEmpty()) return m_finishedAudit;
    QJsonObject audit = this->audit();
    audit.insert(QStringLiteral("state"), finalState);
    audit.insert(QStringLiteral("endedAt"), now.toString(Qt::ISODate));
    audit.insert(QStringLiteral("launches"), m_launches);
    if (!rollbackResult.isEmpty()) audit.insert(QStringLiteral("rollback"), rollbackResult);
    if (!m_notes.isEmpty()) audit.insert(QStringLiteral("notes"), QJsonArray::fromStringList(m_notes));
    if (!m_transactionId.isEmpty()) {
        const QString dir = AgentPaths::transactionsDir() + QLatin1Char('/') + m_transactionId;
        if (QDir().mkpath(dir)) {
            const QString path = dir + QStringLiteral("/audit.json");
            QSaveFile file(path);
            if (file.open(QIODevice::WriteOnly) &&
                file.write(QJsonDocument(audit).toJson(QJsonDocument::Indented)) >= 0 &&
                file.commit()) {
                audit.insert(QStringLiteral("path"),
                             QStringLiteral("transactions/%1/audit.json").arg(m_transactionId));
            }
        }
    }
    m_finishedAudit = audit;
    return audit;
}

}  // namespace AgentAutoSafe
