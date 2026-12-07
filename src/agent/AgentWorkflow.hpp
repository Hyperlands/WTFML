/**
 * @file AgentWorkflow.hpp
 * @brief Stage 2 工作流状态机：Collect → Analyze → Plan → AwaitPlanApproval → Execute*
 * → Verify → Report（docs/features/AGENT.md §11.3）。
 *
 * 这一层只记事实：当前技能、提交的计划、每步结果、证据 id。工具分派与审批在
 * `AgentCompositeToolEngine`/`AgentWorkflowEngine`；提示词在 `AgentSkill`。
 *
 * 硬约束：计划必须由结构化工具提交并本地校验（自然语言计划不算）；计划批准一次覆盖计划内
 * 的写步骤，判断"是不是计划里的这一步"要比工具名**加整份参数**（`planCovers()`）；验证失败
 * 或用户拒绝某一步，阶段直接转 `Failed`，`workflow.finish` 会拒绝。
 */

#pragma once

#include "AgentSkill.hpp"
#include "AgentTool.hpp"

#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

struct AgentPlanStep {
    QString tool;          ///< 工具内部名
    QJsonObject arguments;
    QString reason;
    bool verify = false;   ///< 验证步：必须是只读工具，执行后检查关键项是否恢复
    /// `arguments` 里带的执行期引用（`{"$from":"step:N.result.data.workspaceId"}`）。
    /// 提交时只记住路径、不校验取值：`repair.begin` 跑完才有 `workspaceId`，
    /// 让模型在提交计划时就猜一个值只会得到一条本可避免的失败。
    QJsonObject deferredArguments;

    QJsonObject toJson() const;
};

enum class AgentWorkflowStage { Collect, AwaitPlanApproval, Execute, Verify, Report, Failed, Blocked };

class AgentWorkflow {
public:
    void setSkill(const AgentSkill &skill);
    void setInstanceId(const QString &instanceId) { m_instanceId = instanceId; }
    AgentSkill skill() const { return m_skill; }
    /// 换了技能/实例：旧计划作废，证据保留（旧工具结果仍是事实）。
    void reset(const QString &reason = QString());

    /// 本处置从一次崩溃开始（`crashKey` 非空）：完成闸要求先拿到崩溃现场。
    /// 处置状态由控制器在落盘/载入 `AgentRepairState` 时同步过来（#317 E3）。
    void setCrashKey(const QString &crashKey);
    bool requiresCrashDiagnostics() const { return m_hasCrash; }

    AgentWorkflowStage stage() const { return m_stage; }
    QString stageName() const;
    /// 只供界面显示的阶段名；`stageName()` 是给模型和记录用的内部名。
    QString stageLabel() const;
    /// 工作流一直在工作：只剩一种会话之后，没有「启动游戏」那种没有完成闸的模式。
    bool active() const { return true; }
    bool readOnly() const { return m_skill.readOnly; }
    bool requiresPlan() const { return m_skill.requiresPlan; }

    /// 提交计划：字段/工具/风险/步数全部本地校验，未通过不改状态。
    bool submitPlan(const QString &goal, const QList<AgentPlanStep> &steps, QString *problem);
    /**
     * 改计划（#304）：只换**还没执行**的那几步，已执行的步数与证据留着、事务不重开。
     *
     * 为什么需要它：计划里任意一步失败就把全部写入闸死，模型只能回滚事务、重交整份计划。
     * 有这条之后它只改剩下的步骤，接着在同一个工作区里做。
     *
     * 批准状态不跟着走：改完之后阶段回 `AwaitPlanApproval`，要重新出一张计划卡。
     * 计划批准的是“这几步具体写什么”，换掉写的内容就得再点一次头（D5）。
     *
     * @return 只在计划已批准且阶段在 Execute / Verify / Failed 时成立；新步骤走与提交同一套校验。
     */
    bool amendPlan(const QList<AgentPlanStep> &remainingSteps, QString *problem);
    /// 计划是否还有可改的余地（已批准 + 至少执行过零步 + 阶段对得上）。
    bool canAmendPlan() const;
    QString planGoal() const { return m_goal; }
    QList<AgentPlanStep> planSteps() const { return m_steps; }
    QJsonObject planJson() const;
    QString planPreview() const;
    /// 用户对计划卡的决定。拒绝 = 计划作废、阶段回到 Collect。
    void approvePlan(bool approved);

    bool planApproved() const { return m_planApproved; }
    /// Execute 阶段：这个写类工具是不是**当前这一**步（计划按顺序执行，不能跳步）。
    /// 只看工具名，给"结果能不能复用"用；审批判断一律用 `planCovers()`。
    bool stepAllows(const QString &tool) const;
    /// 这次调用是不是**计划内的当前这一步**：计划已批准、阶段在 Execute/Verify、还有下一步，
    /// 而且工具名与**整份参数对象**都对得上（`$from` 字段由执行控制器换成真值后再比）。
    /// 少一个字段、多一个字段都不算计划内 —— 否则计划里少写一个 `content` 就等于开了空白支票。
    bool planCovers(const QString &tool, const QJsonObject &resolvedArguments) const;
    /// 下一步在计划里的下标（== 已执行步数）。
    int nextStepIndex() const;
    void recordResult(const Agent::ToolCall &call, const AgentToolResult &result);

    /// 模型发来的这一发是不是**计划里的那一步**（解析 `$from` 之前判）。
    ///
    /// 与 `stepArgumentsMatch` 的区别：那一处比的是执行控制器把 `$from` 换成真值**之后**的
    /// 参数，键集合必须一模一样；这一处比的是模型原始参数 —— 引用字段模型可以不带
    /// （值它本来就没有），也可以带一个它自己猜的值（要被真值覆盖），其余静态字段必须逐个
    /// 相等、也不许多出计划里没有的键。
    ///
    /// 为什么要有这一处：执行控制器此前只要工具名对得上就把参数整份换成计划那一步的，
    /// 于是一批同名调用会被压成同一发 —— 第一发失败后，同批其它几发按同一份参数命中
    /// 硬错误封口，被误报成「上次已经失败且不可重试」。
    static bool matchesPlannedStep(const AgentPlanStep &step, const QJsonObject &arguments);

    /// 完成闸：缺哪一条就把原因写进 @p problem。
    bool canFinish(QString *problem) const;
    void markFinished();
    void markFailed(const QString &reason);
    QString failureReason() const { return m_failureReason; }

    /// 记录“这一路走不通”的原因（`workflow.reportBlocked`）。
    void markBlocked(const QString &reason);
    bool blocked() const { return m_stage == AgentWorkflowStage::Blocked; }
    QString blockedReason() const { return m_blockedReason; }

    QStringList evidenceIds() const { return m_evidenceIds; }
    QJsonObject statusJson() const;
    QString statusLine() const;

private:
    /// 校验候选步骤。续做时 completedCount 是已执行前缀的长度。
    bool validateSteps(const QList<AgentPlanStep> &steps, QList<AgentPlanStep> *normalized,
                       QString *problem, int completedCount = 0) const;
    bool isRepairStep(const AgentPlanStep &step) const;
    bool isVerifyStep(const AgentPlanStep &step) const;
    /// 这一步声明的参数（静态字段 + `$from` 字段）和这次调用的参数是不是同一份。
    static bool stepArgumentsMatch(const AgentPlanStep &step, const QJsonObject &arguments);

    AgentSkill m_skill;
    QString m_instanceId;
    /// 本处置从崩溃开始（`crashKey` 非空）：完成闸要求碰过崩溃诊断。
    bool m_hasCrash = false;
    AgentWorkflowStage m_stage = AgentWorkflowStage::Collect;
    QString m_goal;
    QList<AgentPlanStep> m_steps;
    bool m_planApproved = false;
    QStringList m_evidenceIds;
    QSet<QString> m_touchedTools;
    int m_executedSteps = 0;
    int m_failedSteps = 0;
    QString m_failureReason;
    QString m_blockedReason;
    bool m_verified = false;
};
