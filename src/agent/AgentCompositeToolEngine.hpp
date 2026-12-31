/**
 * @file AgentCompositeToolEngine.hpp
 * @brief 把文件工具、启动器工具、工作流工具（以及后续 MCP）合成一个给 `AgentLoop` 用的引擎。
 *
 * 分派按内部工具名走 `handles()`，不试错调用；审批请求记住是哪个子引擎发出来的，决定时
 * 只交回给那一个。技能白名单、只读与失败阶段这三道闸也在这里——子引擎不知道当前是哪个会话，
 * 也不该知道。计划批准覆盖哪一步（`AgentWorkflow::planCovers()`）在这里判，判完把结论填进
 * 统一审批入口的 `Context`；子引擎只按 `Verdict` 执行。
 */

#pragma once

#include "AgentApprovalPolicy.hpp"
#include "AgentAutoSafe.hpp"
#include "AgentTool.hpp"
#include "AgentWorkflow.hpp"

#include <QHash>
#include <QList>
#include <QPair>
#include <QSet>
#include <QString>

#include <functional>

class AgentCompositeToolEngine : public AgentToolEngine {
public:
    AgentCompositeToolEngine() = default;

    void addEngine(AgentToolEngine *engine);
    QList<AgentToolEngine *> engines() const { return m_engines; }
    void setWorkflow(AgentWorkflow *workflow) { m_workflow = workflow; }
    /// Auto-safe 事务授权（D12）：授权范围内的写/启动工具不再逐次弹审批。
    /// 每次工具调用前会拿这三个值调一次 `Authorizer::revalidate()` —— 会话/实例被换掉就
    /// 当场关掉，不会拿着旧授权继续跑。
    void setAutoSafe(AgentAutoSafe::Authorizer *authorizer) { m_autoSafe = authorizer; }
    void setAutoSafeContext(const QString &sessionId, const QString &instanceId) {
        m_autoSafeSessionId = sessionId;
        m_autoSafeInstanceId = instanceId;
    }
    /// 当前权限档（#317）：控制器从 `AgentSettings::permissionMode()` 同步。
    void setPermissionMode(AgentPermissionMode mode) { m_permissionMode = mode; }
    AgentPermissionMode permissionMode() const { return m_permissionMode; }
    void setStrictEgress(bool strict) { m_strictEgress = strict; }
    /// 本会话的工具可用性（服务端会话没有客户端实例锁）。每次下发工具表与派发时现算，
    /// 提供者必须无副作用：不能触发自动锁定实例。
    using AvailabilityProvider = std::function<AgentToolAvailability()>;
    void setAvailabilityProvider(AvailabilityProvider provider) {
        m_availability = std::move(provider);
    }
    /// 完全访问档自动执行完成后的回调：产出工具名、摘要与还原句柄，供控制器发信号给界面。
    using AutoExecutedSink = std::function<void(const AgentApprovalPolicy::AutoExecutedRecord &)>;
    void setAutoExecutedSink(AutoExecutedSink sink) { m_autoExecutedSink = std::move(sink); }
    /// 本处置的活动事务 {transactionId, workspaceId}；没有就回 {}。由控制器从任务状态现查
    /// （#209 B2-3）：Auto-safe 不再自己留一份会和任务状态分叉的事务副本。
    using TransactionSource = std::function<QPair<QString, QString>()>;
    void setTransactionSource(TransactionSource source) {
        m_transactionSource = std::move(source);
    }

    QJsonArray schemas() const override;
    bool allowsResultReuse(const Agent::ToolCall &call) const override;
    /// 这一发能不能和同批里还在跑的只读调用并发：看它落在哪个子引擎上（#499 第 2 项）。
    bool allowsConcurrentRead(const Agent::ToolCall &call) const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    AgentToolResult resolveSessionApproval(const QString &approvalId) override;
    /// 权限档 / 严格外发变了之后重算一张还挂着的审批卡：按**现在的**档位与外发结论再判一次。
    /// @return true = 新档位允许（调用方直接走 `resolveApproval(id, true)` 放行，与用户点「允许」同一条路）；
    ///         false = 仍需人工确认（卡原样留着）或这张卡已经不在。
    bool pendingApprovalAllowsNow(const QString &approvalId) const;
    void cancelPending() override;
    bool committing() const override;
    bool handles(const QString &internalName) const override;
    /// 异步子引擎（MCP）的结果先记进工作流账，再交给 Loop。
    void setCompletionSink(AgentToolSink sink) override;
    /// 一轮工具调用开始：往下转给每个子引擎（执行控制器靠它清掉上一批的同参复用表）。
    void beginToolBatch() override;
    /// 会话内的 skill 记账往下转（只有 `skill.load` 用，见 `AgentToolEngine`）。
    void setSkillLoadState(const QStringList &loadedIds, bool compacted) override;

    /// 当前错误/拒绝对话用的一句人话（给 UI 的提示用）。
private:
    AgentToolEngine *findEngine(const QString &internalName) const;
    /// 当前会话的可用性事实；没接提供者时按「什么都能用」。
    AgentToolAvailability currentAvailability() const;
    /// 全部子引擎的工具声明，不过白名单（`schemas()` 在这一层之上按技能过滤）。
    QJsonArray engineSchemas() const;
    /// 技能白名单 + 只读 + 失败阶段三道闸。`reason` 为空表示放行。
    ///
    /// 顺手带回判闸用的 `context`：`invoke()` 只按它挑错误码，不重判一遍闸 ——
    /// 判两次迟早判出两套结论。
    struct GateDecision {
        QString reason;
        AgentApprovalPolicy::Context context;
    };
    GateDecision gate(const Agent::ToolCall &call) const;
    /// 判闸（或替用户点"允许"）用的上下文：技能、阶段、计划覆盖与 Auto-safe 的事实一次填好。
    AgentApprovalPolicy::Context policyContext(const Agent::ToolCall &call,
                                              bool workflowGate) const;

    /// ApprovalRequired 时再问一次统一审批入口：计划覆盖或 Auto-safe 授权内就替用户点"允许"，
    /// 否则原样交回 UI。
    AgentToolResult applyAllowance(const Agent::ToolCall &call, const AgentToolResult &result,
                                   AgentToolEngine *engine);
    AgentToolResult resolveApprovalInternal(const QString &approvalId, bool approved,
                                            bool sessionScope);
    /// 记审计需要的节点：repair.begin 绑事务、repair.verify 记验证、repair.finish 收尾写审计，
    /// 以及事务内写操作/启动操作终态记账。
    void observeResult(const Agent::ToolCall &call, AgentToolResult *result);
    void notifyAutoExecuted(const Agent::ToolCall &call, const AgentToolResult &result) const;

    QList<AgentToolEngine *> m_engines;
    AgentWorkflow *m_workflow = nullptr;
    AgentAutoSafe::Authorizer *m_autoSafe = nullptr;
    QString m_autoSafeSessionId;
    QString m_autoSafeInstanceId;
    AgentPermissionMode m_permissionMode = AgentPermissionMode::Ask;
    bool m_strictEgress = false;
    AvailabilityProvider m_availability;
    TransactionSource m_transactionSource;
    AutoExecutedSink m_autoExecutedSink;
    QHash<QString, AgentToolEngine *> m_approvalOwner;
    QHash<QString, Agent::ToolCall> m_approvalCalls;
    /// 挂起的那张卡本身（外发结论、档位等）：重评估时要拿它当时的外发结论再判一遍。
    QHash<QString, QJsonObject> m_approvalRequests;
    QSet<QString> m_pendingAutoExecuted;
    AgentToolSink m_sink;
};
