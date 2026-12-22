/**
 * @file AgentRepairToolEngine.hpp
 * @brief `repair.begin/diff/verify/finish/status`：事务工具层。
 *
 * 事务日志与差异在 `AgentRepairTransaction`；建工作区/提交在 `AgentRepairHost`；
 * 验证复用 `instance.testLaunch` 的 `AgentLaunchHost`。工具只做参数校验、审批、
 * 状态检查和异步交付。
 */

#pragma once

#include "AgentLaunchHost.hpp"
#include "AgentRepairHost.hpp"
#include "AgentRepairTransaction.hpp"
#include "AgentTestLaunch.hpp"
#include "AgentTool.hpp"

#include <QHash>
#include <QJsonObject>
#include <QString>

namespace AgentAutoSafe {
class Authorizer;
}

class AgentRepairToolEngine : public AgentToolEngine {
public:
    using ContextProvider = std::function<AgentToolContext(QString *problem)>;

    AgentRepairToolEngine(AgentRepairHost *repairHost, AgentLaunchHost *launchHost,
                          ContextProvider provider);

    static QList<AgentToolSpec> specs();
    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    void cancelPending() override;
    bool handles(const QString &internalName) const override;
    void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
    void setHosts(AgentRepairHost *repairHost, AgentLaunchHost *launchHost);
    /// Auto-safe（D12）：验证失败时自动回滚事务，并把回滚结果并进验证结果。
    /// 只读授权器这一份开关状态（`enabled()`），不另留副本；调用方保证它活得比这个引擎久。
    void setAutoSafe(const AgentAutoSafe::Authorizer *authorizer) { m_autoSafe = authorizer; }

private:
    struct Pending {
        enum class Kind { Begin, FinishCommit, DiffRead };
        Kind kind = Kind::Begin;
        Agent::ToolCall call;
        AgentToolContext context;
        QStringList scopes;
        QString transactionId;
        QString symptomKey;   ///< 病例库症状键（可选，模型从崩溃快照里抄来）
        QString displayName;
        QString summary;
        QString preview;
        QString backupHint;
        QJsonObject egress;
        QJsonObject data;
        /// 预算请求与预检结果（仅 Begin）：放行时原样交给宿主。
        AgentRepairBudgetRequest budget;
        qint64 scopeBytes = 0;
        qint64 budgetBytes = 0;
        QString grantedBy;
        bool requiresBudgetConfirm = false; ///< 超过自动上限：这张卡不归自动放行管
        /// 验证没过仍要提交（`allowNonFatal`）：这张卡不归计划批准与 Auto-safe 管。
        bool requiresUserConfirm = false;
        bool nonFatalCommit = false; ///< 放行后提交时要在事务记录里记下这一条
    };

    AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message,
                                const QString &errorCode = QString()) const;
    AgentToolResult handleBegin(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleDiff(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleVerify(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleFinish(const Agent::ToolCall &call, const AgentToolContext &context);
    /// `repair.recover`：处理别的会话留下的活动事务（rollback 结束草稿 / adopt 绑到当前会话）。
    AgentToolResult handleRecover(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleStatus(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult approvalRequired(const Pending &pending);
    void finishVerification(const Agent::ToolCall &call, const AgentTestLaunchSummary &summary);
    void deliver(const Agent::ToolCall &call, const AgentToolResult &result);
    /// 病例库（P2）：把这份事务的动作标签与验证结果写进本地病例库（默认关闭时空转）。
    void recordCaseFor(const QString &transactionId, bool verified, const QString &outcome);

    AgentRepairHost *m_repairHost = nullptr;
    AgentLaunchHost *m_launchHost = nullptr;
    ContextProvider m_provider;
    AgentToolSink m_sink;
    AgentRepairTransactionStore m_store;
    QHash<QString, Pending> m_pending;
    bool m_active = false;
    const AgentAutoSafe::Authorizer *m_autoSafe = nullptr;
    Agent::ToolCall m_activeCall;
    Agent::ToolCall m_autoRollbackCall;
    AgentToolResult m_autoRollbackBase;
};
