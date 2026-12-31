#include "controllers/AgentTaskLedger.hpp"

#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentWorkflow.hpp"
#include "tasks/TaskManager.hpp"

namespace {
QString tool(const Agent::ToolCall &call) { return AgentToolRegistry::internalName(call.name); }
QString arg(const Agent::ToolCall &call, const char *key) {
    return call.arguments.value(QLatin1String(key)).toString();
}
/// 计划卡：`workflow.submitPlan` 与 `workflow.amendPlan` 弹的是同一类卡，用户点头/摇头针对的是
/// 整份计划，不是计划里的某一步。
bool isPlanCard(const QString &name) {
    return name == QStringLiteral("workflow.submitPlan") || name == QStringLiteral("workflow.amendPlan");
}
}  // namespace

AgentTaskLedger::AgentTaskLedger(AgentWorkflow *workflow, QObject *parent)
    : QObject(parent), m_workflow(workflow) {}

void AgentTaskLedger::attach(AgentLoop *loop) {
    connect(loop, &AgentLoop::toolCallStarted, this, &AgentTaskLedger::onToolStarted);
    connect(loop, &AgentLoop::approvalRequested, this,
            [this](const QString &, const Agent::ToolCall &call, const QJsonObject &) {
                onApprovalRequested(call);
            });
    connect(loop, &AgentLoop::toolCallFinished, this, &AgentTaskLedger::onToolFinished);
    connect(loop, &AgentLoop::stateChanged, this, &AgentTaskLedger::onLoopState);
    connect(loop, &AgentLoop::turnFailed, this, &AgentTaskLedger::onTurnFailed);
}

AgentTaskLedger::Policy AgentTaskLedger::policyFor(const QString &name) {
    static const QStringList longTools{
        QStringLiteral("instance.integrity"),   QStringLiteral("mods.verifyFiles"),
        QStringLiteral("mods.analyzeCompatibility"), QStringLiteral("backup.create"),
        QStringLiteral("backup.restore"),       QStringLiteral("mods.installFix"),
        QStringLiteral("instance.testLaunch"),  QStringLiteral("mods.bisect")};
    static const QStringList quickWrites{QStringLiteral("fs.write"), QStringLiteral("mods.setEnabled"),
                                         QStringLiteral("mods.remove"), QStringLiteral("settings.set")};
    if (longTools.contains(name)) return Policy::Long;
    if (quickWrites.contains(name)) return Policy::QuickWrite;
    return Policy::None;
}

bool AgentTaskLedger::isPlanStep(const QString &name) const {
    // 计划不再是写操作的前提，所以只看「计划已批准、正在执行/验证、而且是当前这一步」。
    return m_workflow != nullptr && m_workflow->planApproved() &&
           (m_workflow->stage() == AgentWorkflowStage::Execute ||
            m_workflow->stage() == AgentWorkflowStage::Verify) &&
           m_workflow->stepAllows(name);
}

Tasks::TaskKind AgentTaskLedger::kindFor(const QString &name) const {
    if (name == QStringLiteral("instance.integrity") || name == QStringLiteral("mods.verifyFiles"))
        return Tasks::TaskKind::Integrity;
    if (name.startsWith(QStringLiteral("backup."))) return Tasks::TaskKind::Backup;
    if (name == QStringLiteral("mods.installFix")) return Tasks::TaskKind::Download;
    // 测试启动不记成 Launch：那一类的取消/会话号/崩溃卡片都按真启动走。
    return Tasks::TaskKind::Other;
}

QString AgentTaskLedger::titleFor(const Agent::ToolCall &call, const QString &name) const {
    const Context ctx = context();
    QString instance = ctx.instanceName.isEmpty() ? ctx.instanceId : ctx.instanceName;
    if (instance.isEmpty()) instance = arg(call, "instanceId");
    if (name == QStringLiteral("instance.integrity")) return tr("智能体：检查「%1」的文件").arg(instance);
    if (name == QStringLiteral("mods.verifyFiles")) return tr("智能体：校验「%1」的模组文件").arg(instance);
    if (name == QStringLiteral("mods.analyzeCompatibility")) return tr("智能体：分析「%1」的模组兼容性").arg(instance);
    if (name == QStringLiteral("backup.create")) return tr("智能体：备份「%1」").arg(instance);
    if (name == QStringLiteral("backup.restore")) return tr("智能体：还原「%1」的备份").arg(instance);
    if (name == QStringLiteral("fs.write")) return tr("智能体：修改「%1」中的 %2").arg(instance, arg(call, "path"));
    if (name == QStringLiteral("mods.setEnabled")) {
        return call.arguments.value(QStringLiteral("enabled")).toBool()
                   ? tr("智能体：启用模组 %1").arg(arg(call, "fileName"))
                   : tr("智能体：禁用模组 %1").arg(arg(call, "fileName"));
    }
    if (name == QStringLiteral("mods.remove")) {
        return tr("智能体：从工作区删除模组 %1").arg(arg(call, "fileName"));
    }
    if (name == QStringLiteral("settings.set")) return tr("智能体：修改启动器设置");
    if (name == QStringLiteral("mods.installFix")) return tr("智能体：下载修复模组");
    if (name == QStringLiteral("instance.testLaunch")) return tr("智能体：测试启动「%1」").arg(instance);
    if (name == QStringLiteral("mods.bisect")) return tr("智能体：二分定位「%1」的问题模组").arg(instance);
    return name;
}

Tasks::TaskId AgentTaskLedger::beginTask(Tasks::TaskKind kind, const QString &title,
                                         const QList<Tasks::TaskStep> &steps) {
    if (m_tasks == nullptr) return Tasks::invalidTaskId();
    const Context ctx = context();
    Tasks::TaskCapabilities caps;
    caps.canCancel = true;
    caps.canOpenAgentSession = !ctx.sessionId.isEmpty();
    const Tasks::TaskId id = m_tasks->begin(kind, title, ctx.instanceId, steps, caps);
    m_sessions.insert(id, ctx.sessionId);
    return id;
}

bool AgentTaskLedger::isActive(Tasks::TaskId id) const {
    return m_tasks != nullptr && owns(id) && m_tasks->has(id) &&
           Tasks::isActiveState(m_tasks->snapshot(id).state);
}

void AgentTaskLedger::setWaiting(Tasks::TaskId id, bool waiting, const QString &detail) {
    if (!isActive(id)) return;
    m_tasks->setWaitingUser(id, waiting);
    m_tasks->setDetail(id, detail);
}

void AgentTaskLedger::setCancelBlocked(Tasks::TaskId id, const QString &reason) {
    if (!isActive(id)) return;
    Tasks::TaskCapabilities caps = m_tasks->snapshot(id).capabilities;
    caps.canCancel = reason.isEmpty();
    caps.cancelBlockedReason = reason;
    m_tasks->setCapabilities(id, caps);
}

void AgentTaskLedger::cancelWith(Tasks::TaskId *id, const QString &detail) {
    if (m_tasks != nullptr && *id != Tasks::invalidTaskId()) {
        if (isActive(*id)) m_tasks->setDetail(*id, detail);
        m_tasks->cancel(*id);
    }
    if (id == &m_planTask) {
        m_planFailures.clear();
        m_planUnrecovered = false;
    }
    *id = Tasks::invalidTaskId();
}

QList<Tasks::TaskStep> AgentTaskLedger::planStepRows() const {
    QList<Tasks::TaskStep> rows;
    if (m_workflow == nullptr) return rows;
    for (const AgentPlanStep &step : m_workflow->planSteps()) {
        Tasks::TaskStep row;
        row.name = step.reason.trimmed().isEmpty() ? step.tool : step.reason.trimmed().left(60);
        rows.append(row);
    }
    return rows;
}

void AgentTaskLedger::ensurePlanTask() {
    if (m_tasks == nullptr || isActive(m_planTask) || m_workflow == nullptr ||
        !m_workflow->planApproved() || m_workflow->stage() == AgentWorkflowStage::Failed ||
        m_workflow->stage() == AgentWorkflowStage::Report) {
        return;
    }
    const Context ctx = context();
    const QString instance = ctx.instanceName.isEmpty() ? ctx.instanceId : ctx.instanceName;
    m_planTask = beginTask(Tasks::TaskKind::Other, tr("智能体修复计划：%1").arg(instance), planStepRows());
    m_tasks->setDetail(m_planTask, m_workflow->planGoal());
    syncPlan();
}

void AgentTaskLedger::refreshPlanTask() {
    if (m_tasks == nullptr || m_workflow == nullptr) return;
    if (!isActive(m_planTask)) {
        // 没有活动行才新建：工作流仍失败或已作废时 ensurePlanTask() 自己不建。
        ensurePlanTask();
        return;
    }
    // 改计划获批：原位换掉步骤表，任务号不变 —— 同一件事不因为改了一次计划变成两行。
    // detail 回到计划目标；之前失败的原因留在 m_planFailures 里，这一行真判失败时进 errorSummary。
    m_tasks->setSteps(m_planTask, planStepRows());
    m_tasks->setDetail(m_planTask, m_workflow->planGoal());
    // 获批的新计划把「没挽回的失败」清掉：接下来做完就算成功。
    if (m_workflow->planApproved()) m_planUnrecovered = false;
}

void AgentTaskLedger::notePlanFailure(const QString &reason) {
    const QString trimmed = reason.trimmed();
    if (trimmed.isEmpty() || m_planFailures.contains(trimmed)) return;
    m_planFailures.append(trimmed);
}

void AgentTaskLedger::failPlanRow() {
    if (isActive(m_planTask)) {
        notePlanFailure(m_workflow->failureReason());
        QString summary = m_planFailures.join(QLatin1Char('\n'));
        if (summary.isEmpty()) summary = m_workflow->failureReason();
        m_tasks->fail(m_planTask, summary);
    }
    // 收尾之后迟到的结果、回合状态都不再改判：号已经交出去了。
    m_planTask = Tasks::invalidTaskId();
    m_planFailures.clear();
    m_planUnrecovered = false;
}

bool AgentTaskLedger::closeFailedPlan() {
    if (m_workflow == nullptr || m_workflow->stage() != AgentWorkflowStage::Failed) return false;
    failPlanRow();
    return true;
}

void AgentTaskLedger::syncPlan() {
    if (!isActive(m_planTask) || m_workflow == nullptr) return;
    if (!m_workflow->planApproved()) {
        // 计划卡还在等用户点头（提交 / 修订）：这一行先留着，等决定下来再按工作流状态收。
        if (m_workflow->stage() == AgentWorkflowStage::AwaitPlanApproval &&
            !m_workflow->planSteps().isEmpty()) {
            return;
        }
        cancelWith(&m_planTask, tr("计划已作废。"));
        return;
    }
    const int total = m_tasks->snapshot(m_planTask).steps.size();
    const int next = m_workflow->nextStepIndex();
    for (int i = 0; i < qMin(next, total); ++i)
        m_tasks->setStepState(m_planTask, i, Tasks::TaskStepState::Done);
    if (m_workflow->stage() == AgentWorkflowStage::Failed) {
        // 一步失败不等于这件事完了：模型还能 workflow.amendPlan 换掉剩下的步骤接着做。
        // 所以这里只把原因记在当前这一步和详情上，任务保持活动，等回合收尾再定终态。
        const QString reason = m_workflow->failureReason();
        if (next < total)
            m_tasks->setStepState(m_planTask, next, Tasks::TaskStepState::Failed, reason);
        notePlanFailure(reason);
        m_planUnrecovered = true;
        m_tasks->setDetail(m_planTask, reason);
        return;
    }
    if (m_workflow->stage() == AgentWorkflowStage::Report) {
        if (m_planUnrecovered) {
            // 失败之后没改计划，走 workflow.reportBlocked → workflow.finish 收的尾：
            // 这一行不能算成功，失败结论和全部原因都留下。
            failPlanRow();
            return;
        }
        m_tasks->succeed(m_planTask);
        m_planTask = Tasks::invalidTaskId();
        m_planFailures.clear();
    }
}

void AgentTaskLedger::onToolStarted(const Agent::ToolCall &call) {
    if (m_tasks == nullptr) return;
    const QString name = tool(call);
    m_awaitingApproval = false;
    m_approvalTool.clear();
    m_rejected = false;
    const bool planStep = isPlanStep(name);
    if (planStep) {
        ensurePlanTask();
        setWaiting(m_planTask, false, m_workflow->planGoal());
        if (isActive(m_planTask))
            m_tasks->setStepState(m_planTask, m_workflow->nextStepIndex(), Tasks::TaskStepState::Running);
    }
    if (name == QStringLiteral("repair.finish")) {
        // #498：是否「正在写回」由引擎的 committing() 现答 —— 停在审批卡上、或回滚时照样能取消。
        syncCancelBlocked();
    }
    if (!planStep && policyFor(name) == Policy::Long) {
        m_standalone = beginTask(kindFor(name), titleFor(call, name), {});
        m_standaloneCall = call.id;
    }
}

void AgentTaskLedger::syncCancelBlocked() {
    const bool committing = m_committing && m_committing();
    setCancelBlocked(m_planTask,
                     committing ? tr("正在写回实例文件，完成后才能取消。") : QString());
}

void AgentTaskLedger::onApprovalRequested(const Agent::ToolCall &call) {
    if (m_tasks == nullptr) return;
    m_awaitingApproval = true;
    const QString name = tool(call);
    m_approvalTool = name;
    if (isPlanCard(name)) {
        // 计划卡本身：已有活动计划行（改计划）就摆成「等待确认」；还没有行（首次提交）等批准后再建。
        if (isActive(m_planTask)) setWaiting(m_planTask, true, tr("等待确认"));
        return;
    }
    if (m_standalone == Tasks::invalidTaskId() && !isPlanStep(name) && policyFor(name) == Policy::QuickWrite) {
        m_standalone = beginTask(Tasks::TaskKind::Other, titleFor(call, name), {});
        m_standaloneCall = call.id;
    }
    if (isActive(m_standalone) && m_standaloneCall == call.id) {
        setWaiting(m_standalone, true, tr("等待确认"));
    } else if (isPlanStep(name) && isActive(m_planTask)) {
        setWaiting(m_planTask, true, tr("等待确认"));
    }
}

void AgentTaskLedger::onApprovalResolved(bool approved) {
    if (!m_awaitingApproval || m_tasks == nullptr) return;
    m_awaitingApproval = false;
    const bool planCard = isPlanCard(m_approvalTool);
    m_approvalTool.clear();
    const bool planWaiting = isActive(m_planTask) &&
                             m_tasks->snapshot(m_planTask).state == Tasks::TaskState::WaitingUser;
    if (approved) {
        if (isActive(m_standalone)) setWaiting(m_standalone, false, QString());
        if (planWaiting) setWaiting(m_planTask, false, m_workflow->planGoal());
        // 放行之后提交才真的开始写盘：按引擎此刻的状态重算「能不能取消」。
        syncCancelBlocked();
        return;
    }
    m_rejected = true;
    if (isActive(m_standalone)) {
        cancelWith(&m_standalone, tr("已拒绝，未修改任何内容。"));
    } else if (!planCard && planWaiting) {
        const int step = m_workflow->nextStepIndex();
        m_tasks->setStepState(m_planTask, step, Tasks::TaskStepState::Failed);
        cancelWith(&m_planTask, tr("已拒绝第 %1 步，计划未继续。").arg(step + 1));
    }
    // 计划卡被拒：不把换进来的步骤标失败，也不在这儿收尾 —— 已有那一行由 onToolFinished 按
    // 工作流作废收成「计划已作废。」，首次提交被拒时本来就没有行。
}

void AgentTaskLedger::onToolFinished(const Agent::ToolCall &call, const AgentToolResult &result) {
    if (m_tasks == nullptr) return;
    const QString name = tool(call);
    if (name == QStringLiteral("repair.finish")) {
        syncCancelBlocked();
    }
    if (isActive(m_standalone) && m_standaloneCall == call.id && !m_rejected) {
        if (result.status == AgentToolResult::Status::Ok) {
            m_tasks->setDetail(m_standalone, result.summary);
            m_tasks->succeed(m_standalone);
        } else {
            m_tasks->fail(m_standalone, result.summary);
        }
    }
    if (m_standaloneCall == call.id) {
        m_standalone = Tasks::invalidTaskId();
        m_standaloneCall.clear();
    }
    m_rejected = false;
    if (isPlanCard(name) && result.status == AgentToolResult::Status::Ok) {
        // 计划卡获批（提交或修订）：活动行原位换成当前步骤，没有活动行才新建。
        refreshPlanTask();
    }
    syncPlan();
}

void AgentTaskLedger::onLoopState(AgentLoop::State state) {
    switch (state) {
    case AgentLoop::State::Preparing:
    case AgentLoop::State::Compacting:
    case AgentLoop::State::Requesting:
    case AgentLoop::State::ExecutingTool:
        if (!m_awaitingApproval && isActive(m_planTask) &&
            m_tasks->snapshot(m_planTask).state == Tasks::TaskState::WaitingUser) {
            setWaiting(m_planTask, false, m_workflow->planGoal());
        }
        break;
    case AgentLoop::State::Completed:
        syncPlan();
        // 工作流还停在失败上：这一行到此判失败一次，之后迟到的事件不再改判。
        if (closeFailedPlan()) break;
        if (isActive(m_planTask)) setWaiting(m_planTask, true, tr("等待在会话中继续"));
        break;
    case AgentLoop::State::Cancelled:
        m_awaitingApproval = false;
        syncCancelBlocked();
        cancelWith(&m_standalone, tr("已离开智能体页或已停止，操作未继续。"));
        cancelWith(&m_planTask, tr("已离开智能体页或已停止，操作未继续。"));
        break;
    case AgentLoop::State::Idle:
    case AgentLoop::State::AwaitingApproval:
    case AgentLoop::State::Failed:
        break;  // 失败那一刻的原因由 turnFailed 给
    }
}

void AgentTaskLedger::onTurnFailed(const Agent::Error &error) {
    if (m_tasks == nullptr) return;
    m_awaitingApproval = false;
    m_approvalTool.clear();
    if (isActive(m_standalone)) m_tasks->fail(m_standalone, error.message);
    m_standalone = Tasks::invalidTaskId();
    syncPlan();
    // 工作流还停在失败上、这一行还活着：回合自己出的错也是这条任务失败的原因。
    if (m_workflow != nullptr && m_workflow->stage() == AgentWorkflowStage::Failed &&
        isActive(m_planTask)) {
        notePlanFailure(error.message);
    }
    if (closeFailedPlan()) return;
    if (isActive(m_planTask)) setWaiting(m_planTask, true, tr("等待在会话中继续"));
}

void AgentTaskLedger::onWorkflowReset() {
    cancelWith(&m_standalone, tr("计划已作废。"));
    cancelWith(&m_planTask, tr("计划已作废。"));
    m_awaitingApproval = false;
    m_approvalTool.clear();
}

bool AgentTaskLedger::canCancel(Tasks::TaskId id) const {
    if (!isActive(id) || (id != m_planTask && id != m_standalone)) return false;
    if (id != m_planTask) return true;
    return !(m_committing && m_committing());
}

bool AgentTaskLedger::cancelFromTaskCenter(Tasks::TaskId id) {
    if (!canCancel(id)) return false;
    if (id == m_planTask) {
        const Context ctx = context();
        AgentRepairTransactionStore transactions;
        // 定案 9：任务中心取消不回滚未提交的修复事务，只把这件事说清楚。
        const bool pendingTransaction =
            !ctx.instanceId.isEmpty() && transactions.activeForInstance(ctx.instanceId, nullptr, nullptr);
        m_workflow->markFailed(tr("已在任务中心取消。"));
        cancelWith(&m_planTask, pendingTransaction ? tr("修复事务未提交，原实例未改动。") : tr("已在任务中心取消。"));
    } else {
        cancelWith(&m_standalone, tr("已在任务中心取消。"));
    }
    m_awaitingApproval = false;
    return true;
}
