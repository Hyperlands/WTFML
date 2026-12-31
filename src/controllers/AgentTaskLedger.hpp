/**
 * @file AgentTaskLedger.hpp
 * @brief 智能体操作进入任务中心（#130）：把会改实例、要等确认或耗时的工具调用记成任务。
 *
 * 只认三样东西：任务账本（`Tasks::TaskManager`）、智能体循环的信号、工作流的状态。
 * 每次事件都从工作流和循环的现状重新推一遍，不另存一份会和它们走散的状态机。
 *
 * 口径（docs/features/AGENT.md「任务中心」一节）：
 * - 只读工具不记；校验/分析/备份/下载/测试启动这类耗时工具开始就记一项；
 * - 快写类（`fs.write`、`mods.setEnabled`、`mods.remove`、`settings.set`）只有真的弹了确认才记；
 * - 已批准计划里的每一步（含 Auto-safe 自动放行的）不另记，算计划任务的一步；
 * - 计划任务在 `workflow.submitPlan` 获批时建；`workflow.amendPlan` 获批时原位换掉还没执行的
 *   那几步，新的 `workflow.submitPlan` 获批时原位换掉整份步骤，任务号都不变。`workflow.finish`
 *   成功、回合收尾时工作流仍失败、循环被取消（停止 / 换会话 / 关窗口）、计划作废时收尾。
 *   普通切页不收尾。
 * - 计划里某一步失败**不收尾**：那一行保持活动、当前步标失败、详情写原因，模型还能改计划接着做；
 *   回合结束（`Completed` / `turnFailed`）时工作流仍停在失败上，才把这一行判失败一次。
 * - 失败之后没改计划、改走 `workflow.reportBlocked` → `workflow.finish` 收尾的，那一行仍判失败、
 *   全部原因留在 `errorSummary`；改计划获批才清掉「未恢复失败」，那之后做完才算成功。
 * - 计划卡被拒：已有那一行显示「计划已作废。」，首次提交被拒时本来就没有行；拒绝计划里的单步
 *   才是「已拒绝第 N 步，计划未继续。」。
 * - 「查看会话」只在本次运行内有效：任务号 → 会话号的表只在内存里。
 */

#pragma once

#include "agent/AgentLoop.hpp"
#include "tasks/TaskSnapshot.hpp"

#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>

class AgentWorkflow;
namespace Tasks { class TaskManager; }

class AgentTaskLedger : public QObject {
    Q_OBJECT

public:
    struct Context {
        QString sessionId;
        QString instanceId;
        QString instanceName;
    };

    explicit AgentTaskLedger(AgentWorkflow *workflow, QObject *parent = nullptr);

    /// 账本晚于控制器建（MainWindow 里任务中心后建）；没接上之前什么都不记。
    void setTaskManager(Tasks::TaskManager *tasks) { m_tasks = tasks; }
    void setContextProvider(std::function<Context()> provider) { m_context = std::move(provider); }
    /// 「正在写回实例文件」的现答（#498）：接引擎的 `committing()`。没接就按「没在写」算。
    /// 停在审批卡上、回滚、以及验证/建工作区期间都算「可以取消」。
    void setCommittingProvider(std::function<bool()> provider) {
        m_committing = std::move(provider);
    }
    void attach(AgentLoop *loop);

    // ---- 事件（attach() 接到循环信号上；测试直接调） ----
    void onToolStarted(const Agent::ToolCall &call);
    void onApprovalRequested(const Agent::ToolCall &call);
    /// 控制器在把用户的决定交给循环**之前**调：拒绝要和「执行失败」分开说。
    void onApprovalResolved(bool approved);
    void onToolFinished(const Agent::ToolCall &call, const AgentToolResult &result);
    void onLoopState(AgentLoop::State state);
    void onTurnFailed(const Agent::Error &error);
    /// 换会话 / 换技能 / 换实例后调：工作流的计划没了，计划任务作废。
    void onWorkflowReset();

    // ---- 任务中心 ----
    bool owns(Tasks::TaskId id) const { return m_sessions.contains(id); }
    bool isActive(Tasks::TaskId id) const;
    bool isPlanTask(Tasks::TaskId id) const { return id != Tasks::invalidTaskId() && id == m_planTask; }
    /// 「取消」此刻点得动吗（`repair.finish` 写回实例文件那一段点不动）。
    bool canCancel(Tasks::TaskId id) const;
    /// 收掉这一项（计划任务另由调用方把工作流标失败、停掉循环）。不回滚未提交的修复事务。
    bool cancelFromTaskCenter(Tasks::TaskId id);
    QString sessionFor(Tasks::TaskId id) const { return m_sessions.value(id); }
    Tasks::TaskId planTask() const { return m_planTask; }
    Tasks::TaskId standaloneTask() const { return m_standalone; }

private:
    enum class Policy { None, Long, QuickWrite, PlanOnly };
    static Policy policyFor(const QString &tool);
    bool isPlanStep(const QString &tool) const;
    Tasks::TaskKind kindFor(const QString &tool) const;
    QString titleFor(const Agent::ToolCall &call, const QString &tool) const;
    Tasks::TaskId beginTask(Tasks::TaskKind kind, const QString &title, const QList<Tasks::TaskStep> &steps);
    void ensurePlanTask();
    /// 计划卡（提交 / 修订）获批：活动行原位换成当前计划步骤，没有活动行才新建。
    void refreshPlanTask();
    QList<Tasks::TaskStep> planStepRows() const;
    void syncPlan();
    /// 记一条本任务的失败原因（同一句只记一次）。
    void notePlanFailure(const QString &reason);
    /// 工作流仍停在失败上：把活动行判失败一次并汇总原因。回 true = 这一行已收尾。
    bool closeFailedPlan();
    /// 把活动行判失败一次，`errorSummary` 汇总攒下的全部原因；号交出去之后不再改判。
    void failPlanRow();
    void setWaiting(Tasks::TaskId id, bool waiting, const QString &detail);
    void setCancelBlocked(Tasks::TaskId id, const QString &reason);
    /// 按引擎此刻的 `committing()` 重算「能不能取消」（#498）。
    void syncCancelBlocked();
    void cancelWith(Tasks::TaskId *id, const QString &detail);
    Context context() const { return m_context ? m_context() : Context{}; }

    AgentWorkflow *m_workflow = nullptr;
    Tasks::TaskManager *m_tasks = nullptr;
    std::function<Context()> m_context;
    QHash<Tasks::TaskId, QString> m_sessions;
    Tasks::TaskId m_planTask = Tasks::invalidTaskId();
    Tasks::TaskId m_standalone = Tasks::invalidTaskId();
    QString m_standaloneCall;      ///< 独立任务对应的工具调用 id
    QString m_approvalTool;        ///< 正在等用户点头的那个工具（区分计划卡与计划步骤）
    /// 本任务攒下的失败原因（去重）；收尾时按行拼进 `errorSummary`。
    QStringList m_planFailures;
    /// 本任务有失败之后还没被获批的新计划救回来（`reportBlocked` 收尾时不能算成功）。
    bool m_planUnrecovered = false;
    bool m_awaitingApproval = false;
    bool m_rejected = false;       ///< 刚拒绝：随后那条失败结果不再改判
    /// 「此刻是不是有事务正在写回实例文件」的现答（接引擎的 `committing()`）。
    std::function<bool()> m_committing;
};
