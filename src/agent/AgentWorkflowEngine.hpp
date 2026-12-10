/**
 * @file AgentWorkflowEngine.hpp
 * @brief 工作流自己的两个工具：`workflow.submitPlan`（计划卡）与 `workflow.finish`（完成闸）。
 *
 * 计划必须结构化提交：字段缺失、工具越权、只读会话里出现写步骤、写步骤缺验证步，全部本地拒绝。
 * 批准计划不等于批准写操作：每个写步骤仍由对应的工具引擎单独弹审批（D5）。
 */

#pragma once

#include "AgentTool.hpp"
#include "AgentWorkflow.hpp"

#include <QHash>
#include <QJsonObject>
#include <QString>

#include <functional>

class AgentWorkflowEngine : public AgentToolEngine {
public:
    explicit AgentWorkflowEngine(AgentWorkflow *workflow);
    /// 计划卡「目标」行用的实例显示名；拿不到（或没设）就是空，卡上整行不显示。
    void setInstanceNameProvider(std::function<QString()> provider) {
        m_instanceName = std::move(provider);
    }

    static QList<AgentToolSpec> specs();
    static bool isWorkflowTool(const QString &internalName);
    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    /// Auto-safe 拒绝时只清掉这张待审批卡；**不**作废已批准的计划（resolveApproval(false) 会）。
    void discardApproval(const QString &approvalId) override;
    void cancelPending() override;
    bool handles(const QString &internalName) const override;

    /// 控制器切技能时同步；引擎不拥有这一层。
    void setWorkflow(AgentWorkflow *workflow) { m_workflow = workflow; }

private:
    struct Pending {
        QString goal;
        QList<AgentPlanStep> steps;
    };

    AgentToolResult handleSubmitPlan(const Agent::ToolCall &call);
    /// 计划跑推一半失败后改剩下那几格：不重开事务，已执行的步骤与证据留着（#304）。
    AgentToolResult handleAmendPlan(const Agent::ToolCall &call);
    /// `submitPlan` 与 `amendPlan` 共用的步骤解析。
    static QList<AgentPlanStep> stepsFrom(const QJsonArray &array);
    /// 计划卡（两个工具共用）；@p plan 是工作流里刚装好的那份。
    AgentToolResult planCard(const Agent::ToolCall &call, const QString &goal,
                             const QList<AgentPlanStep> &steps);
    AgentToolResult handleFinish(const Agent::ToolCall &call);
    AgentToolResult handleStartNewIncident(const Agent::ToolCall &call);
    AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message,
                                const QString &errorCode = QString()) const;

    AgentWorkflow *m_workflow = nullptr;
    std::function<QString()> m_instanceName;
    QHash<QString, Pending> m_pending;
};
