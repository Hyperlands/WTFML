/**
 * @file AgentTaskLedgerTests.cpp
 * @brief #130 / #342：智能体操作进入任务中心。只读不记、弹确认才记快写、计划任务按步推进、
 *        等待用户进出、拒绝/离页/作废的终态、任务中心取消；计划步骤失败后改计划仍用同一行；
 *        失败没挽回就走 reportBlocked 收尾的仍判失败。
 */

#include "Support.hpp"

#include "agent/AgentSkill.hpp"
#include "agent/AgentWorkflow.hpp"
#include "controllers/AgentTaskLedger.hpp"
#include "tasks/TaskManager.hpp"

#include <QJsonObject>

namespace {

Agent::ToolCall callOf(const QString &id, const QString &name, const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = id;
    call.name = name;
    call.arguments = arguments;
    return call;
}

AgentToolResult resultOf(bool ok, const QString &summary = QStringLiteral("完成")) {
    AgentToolResult result;
    result.status = ok ? AgentToolResult::Status::Ok : AgentToolResult::Status::Error;
    result.summary = summary;
    return result;
}

AgentPlanStep planStep(const QString &tool, const QJsonObject &arguments, const QString &reason,
                       bool verify = false) {
    AgentPlanStep step;
    step.tool = tool;
    step.arguments = arguments;
    step.reason = reason;
    step.verify = verify;
    return step;
}

QList<AgentPlanStep> twoSteps() {
    return {planStep(QStringLiteral("mods.setEnabled"),
                     {{QStringLiteral("fileName"), QStringLiteral("a.jar")}, {QStringLiteral("enabled"), false}},
                     QStringLiteral("禁用与 Sodium 冲突的 a.jar")),
            planStep(QStringLiteral("diagnostics.startup"), {}, QString(), true)};
}

/// 改计划交上来的「剩下的步骤」：换掉写的那一步，验证步照旧。
QList<AgentPlanStep> amendedSteps() {
    return {planStep(QStringLiteral("mods.setEnabled"),
                     {{QStringLiteral("fileName"), QStringLiteral("b.jar")}, {QStringLiteral("enabled"), false}},
                     QStringLiteral("改禁用与 Sodium 冲突的 b.jar")),
            planStep(QStringLiteral("diagnostics.startup"), {}, QString(), true)};
}

Agent::ToolCall disableCall(const QString &id, const QString &fileName) {
    return callOf(id, QStringLiteral("mods.setEnabled"),
                  {{QStringLiteral("fileName"), fileName}, {QStringLiteral("enabled"), false}});
}

struct Rig {
    Tasks::TaskManager tasks;
    AgentWorkflow workflow;
    AgentTaskLedger ledger{&workflow};
    /// 每个任务号收到过几发 `taskFinished`（终态只该落一次）。
    QHash<Tasks::TaskId, int> finished;
    /// 引擎的 `committing()` 此刻怎么说（#498：写回实例文件的那一段才置位）。
    bool committing = false;
    Rig() {
        ledger.setTaskManager(&tasks);
        ledger.setContextProvider([] {
            return AgentTaskLedger::Context{QStringLiteral("session-1"), QStringLiteral("demo"),
                                            QStringLiteral("Demo")};
        });
        ledger.setCommittingProvider([this] { return committing; });
        QObject::connect(&tasks, &Tasks::TaskManager::taskFinished, &tasks,
                         [this](Tasks::TaskId id, bool) { ++finished[id]; });
    }
    /// 真流程里复合引擎先记账、循环再发 toolCallFinished：这里照同一顺序喂。
    void run(const Agent::ToolCall &call, bool ok, bool approval = false, bool approved = true,
             const QString &summary = QStringLiteral("完成")) {
        ledger.onToolStarted(call);
        if (approval) {
            ledger.onApprovalRequested(call);
            ledger.onApprovalResolved(approved);
        }
        const AgentToolResult result = resultOf(ok && approved, summary);
        workflow.recordResult(call, result);
        ledger.onToolFinished(call, result);
    }
    bool approvePlan(const QList<AgentPlanStep> &steps) {
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QString problem;
        if (!workflow.submitPlan(QStringLiteral("恢复游戏启动"), steps, &problem)) return false;
        const Agent::ToolCall submit = callOf(QStringLiteral("plan"), QStringLiteral("workflow.submitPlan"));
        ledger.onToolStarted(submit);
        ledger.onApprovalRequested(submit);
        ledger.onApprovalResolved(true);
        workflow.approvePlan(true);
        ledger.onToolFinished(submit, resultOf(true));
        return workflow.planApproved();
    }
    /// 改计划：引擎先改工作流、再弹卡；用户点头/摇头之后工作流才定夺，最后才发结果。
    bool amendPlan(const QList<AgentPlanStep> &remaining, bool approved) {
        const Agent::ToolCall amend = callOf(QStringLiteral("amend"), QStringLiteral("workflow.amendPlan"));
        ledger.onToolStarted(amend);
        QString problem;
        if (!workflow.canAmendPlan() || !workflow.amendPlan(remaining, &problem)) return false;
        ledger.onApprovalRequested(amend);
        ledger.onApprovalResolved(approved);
        workflow.approvePlan(approved);
        ledger.onToolFinished(amend, resultOf(approved, approved ? QStringLiteral("计划已批准")
                                                                : QStringLiteral("用户拒绝了修复计划")));
        return true;
    }
    /// 上报受阻：引擎先把工作流推到 Blocked，循环再发结果。
    void reportBlocked(const QString &reason) {
        const Agent::ToolCall call =
            callOf(QStringLiteral("blocked"), QStringLiteral("workflow.reportBlocked"));
        ledger.onToolStarted(call);
        workflow.markBlocked(reason);
        ledger.onToolFinished(call, resultOf(true));
    }
    /// `workflow.finish`：先过完成闸，过了才推阶段、发结果。
    bool finish() {
        const Agent::ToolCall call = callOf(QStringLiteral("finish"), QStringLiteral("workflow.finish"));
        ledger.onToolStarted(call);
        QString problem;
        if (!workflow.canFinish(&problem)) {
            ledger.onToolFinished(call, resultOf(false, problem));
            return false;
        }
        workflow.markFinished();
        ledger.onToolFinished(call, resultOf(true));
        return true;
    }
};

}  // namespace

void runAgentTaskLedgerTests() {
    section("AT1. 只读不记；快写只在弹确认时记");
    {
        Rig rig;
        rig.run(callOf(QStringLiteral("r1"), QStringLiteral("logs.search")), true);
        rig.run(callOf(QStringLiteral("r2"), QStringLiteral("fs.read")), true);
        check(rig.tasks.all().isEmpty(), "AT1 只读工具一项都不记");
        rig.run(callOf(QStringLiteral("w0"), QStringLiteral("settings.set")), true);
        check(rig.tasks.all().isEmpty(), "AT1 自动放行（没弹确认）的快写不记");

        const Agent::ToolCall set = callOf(QStringLiteral("w1"), QStringLiteral("settings.set"),
                                           {{QStringLiteral("key"), QStringLiteral("memory.xmx")}});
        rig.ledger.onToolStarted(set);
        check(rig.tasks.all().isEmpty(), "AT1 快写开始时还不记");
        rig.ledger.onApprovalRequested(set);
        const Tasks::TaskId id = rig.ledger.standaloneTask();
        const Tasks::TaskSnapshot waiting = rig.tasks.snapshot(id);
        check(id != Tasks::invalidTaskId() && waiting.state == Tasks::TaskState::WaitingUser &&
                  waiting.title == QStringLiteral("智能体：修改启动器设置") &&
                  waiting.detail == QStringLiteral("等待确认") && waiting.kind == Tasks::TaskKind::Other,
              "AT1 弹确认 → 记一项「等待确认」", waiting.title + QLatin1Char('|') + waiting.detail);
        check(waiting.capabilities.canOpenAgentSession && waiting.capabilities.canCancel &&
                  rig.ledger.sessionFor(id) == QStringLiteral("session-1"),
              "AT1 带「查看会话」与会话号");
        rig.ledger.onApprovalResolved(true);
        check(rig.tasks.snapshot(id).state == Tasks::TaskState::Running, "AT1 批准后回到进行中");
        rig.ledger.onToolFinished(set, resultOf(true, QStringLiteral("已修改")));
        check(rig.tasks.snapshot(id).state == Tasks::TaskState::Succeeded, "AT1 执行成功 → 已完成");
        check(rig.tasks.all().size() == 1, "AT1 全程只有这一项");
    }

    section("AT2. 拒绝 / 失败 / 离页 / 回合出错 的终态");
    {
        Rig rig;
        const Agent::ToolCall write = callOf(QStringLiteral("w2"), QStringLiteral("fs.write"),
                                             {{QStringLiteral("path"), QStringLiteral("options.txt")}});
        rig.ledger.onToolStarted(write);
        rig.ledger.onApprovalRequested(write);
        const Tasks::TaskId rejected = rig.ledger.standaloneTask();
        check(rig.tasks.snapshot(rejected).title == QStringLiteral("智能体：修改「Demo」中的 options.txt"),
              "AT2 fs.write 标题带实例名与路径", rig.tasks.snapshot(rejected).title);
        rig.ledger.onApprovalResolved(false);
        rig.ledger.onToolFinished(write, resultOf(false, QStringLiteral("用户拒绝")));
        check(rig.tasks.snapshot(rejected).state == Tasks::TaskState::Cancelled &&
                  rig.tasks.snapshot(rejected).detail == QStringLiteral("已拒绝，未修改任何内容。"),
              "AT2 拒绝 → 已取消，说明未修改", rig.tasks.snapshot(rejected).detail);

        const Agent::ToolCall integrity = callOf(QStringLiteral("l1"), QStringLiteral("instance.integrity"));
        rig.ledger.onToolStarted(integrity);
        const Tasks::TaskId failed = rig.ledger.standaloneTask();
        check(rig.tasks.snapshot(failed).kind == Tasks::TaskKind::Integrity &&
                  rig.tasks.snapshot(failed).state == Tasks::TaskState::Running &&
                  rig.tasks.snapshot(failed).title == QStringLiteral("智能体：检查「Demo」的文件"),
              "AT2 耗时工具开始就记（检查文件 = Integrity）");
        rig.ledger.onToolFinished(integrity, resultOf(false, QStringLiteral("读不到版本文件")));
        check(rig.tasks.snapshot(failed).state == Tasks::TaskState::Failed &&
                  rig.tasks.snapshot(failed).errorSummary == QStringLiteral("读不到版本文件"),
              "AT2 工具失败 → 失败并带原因");

        rig.ledger.onToolStarted(callOf(QStringLiteral("l2"), QStringLiteral("backup.create")));
        const Tasks::TaskId left = rig.ledger.standaloneTask();
        check(rig.tasks.snapshot(left).kind == Tasks::TaskKind::Backup, "AT2 备份记成 Backup");
        rig.ledger.onLoopState(AgentLoop::State::Cancelled);
        check(rig.tasks.snapshot(left).state == Tasks::TaskState::Cancelled &&
                  rig.tasks.snapshot(left).detail == QStringLiteral("已离开智能体页或已停止，操作未继续。"),
              "AT2 停止 / 离页 → 已取消");

        rig.ledger.onToolStarted(callOf(QStringLiteral("l3"), QStringLiteral("instance.testLaunch")));
        const Tasks::TaskId launch = rig.ledger.standaloneTask();
        check(rig.tasks.snapshot(launch).kind == Tasks::TaskKind::Other, "AT2 测试启动不记成 Launch");
        Agent::Error error;
        error.message = QStringLiteral("网络中断");
        rig.ledger.onTurnFailed(error);
        check(rig.tasks.snapshot(launch).state == Tasks::TaskState::Failed &&
                  rig.tasks.snapshot(launch).errorSummary == QStringLiteral("网络中断"),
              "AT2 回合出错 → 失败");
    }

    section("AT3. 计划任务：按步推进，计划内的步骤不另记，等待在会话中继续");
    {
        Rig rig;
        check(rig.approvePlan(twoSteps()), "AT3 计划提交并批准");
        const Tasks::TaskId plan = rig.ledger.planTask();
        Tasks::TaskSnapshot snap = rig.tasks.snapshot(plan);
        check(plan != Tasks::invalidTaskId() && snap.title == QStringLiteral("智能体修复计划：Demo") &&
                  snap.detail == QStringLiteral("恢复游戏启动") && snap.steps.size() == 2 &&
                  snap.steps.at(0).name == QStringLiteral("禁用与 Sodium 冲突的 a.jar") &&
                  snap.steps.at(1).name == QStringLiteral("diagnostics.startup"),
              "AT3 批准计划时建计划任务：步骤 = 计划步骤（理由为空用工具名）", snap.title);

        const Agent::ToolCall disable = callOf(QStringLiteral("s1"), QStringLiteral("mods.setEnabled"),
                                               {{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                                {QStringLiteral("enabled"), false}});
        rig.ledger.onToolStarted(disable);
        check(rig.tasks.snapshot(plan).steps.at(0).state == Tasks::TaskStepState::Running,
              "AT3 第 1 步开始 → 那一步进行中");
        rig.ledger.onApprovalRequested(disable);
        check(rig.tasks.snapshot(plan).state == Tasks::TaskState::WaitingUser &&
                  rig.ledger.standaloneTask() == Tasks::invalidTaskId(),
              "AT3 计划步骤弹确认 → 计划任务等待确认，不另记一项");
        rig.ledger.onApprovalResolved(true);
        rig.workflow.recordResult(disable, resultOf(true));
        rig.ledger.onToolFinished(disable, resultOf(true));
        snap = rig.tasks.snapshot(plan);
        check(snap.state == Tasks::TaskState::Running && snap.steps.at(0).state == Tasks::TaskStepState::Done,
              "AT3 第 1 步完成");

        rig.ledger.onLoopState(AgentLoop::State::Completed);
        snap = rig.tasks.snapshot(plan);
        check(snap.state == Tasks::TaskState::WaitingUser && snap.detail == QStringLiteral("等待在会话中继续"),
              "AT3 回合结束而计划没做完 → 等待在会话中继续");
        rig.ledger.onLoopState(AgentLoop::State::Preparing);
        check(rig.tasks.snapshot(plan).state == Tasks::TaskState::Running, "AT3 用户接着发消息 → 回到进行中");

        rig.run(callOf(QStringLiteral("s2"), QStringLiteral("diagnostics.startup")), true);
        check(rig.tasks.snapshot(plan).steps.at(1).state == Tasks::TaskStepState::Done, "AT3 验证步完成");
        rig.workflow.markFinished();
        rig.ledger.onToolFinished(callOf(QStringLiteral("f"), QStringLiteral("workflow.finish")), resultOf(true));
        check(rig.tasks.snapshot(plan).state == Tasks::TaskState::Succeeded, "AT3 workflow.finish → 已完成");
        check(rig.tasks.all().size() == 1, "AT3 整个计划只有计划任务这一项",
              QString::number(rig.tasks.all().size()));
    }

    section("AT4. 计划步骤失败（先留着这一行）/ 拒绝某一步 / 作废");
    {
        Rig rig;
        rig.approvePlan(twoSteps());
        const Tasks::TaskId plan = rig.ledger.planTask();
        rig.run(disableCall(QStringLiteral("s1"), QStringLiteral("a.jar")), false, false, true,
                QStringLiteral("读不到版本文件"));
        Tasks::TaskSnapshot snap = rig.tasks.snapshot(plan);
        check(rig.workflow.stage() == AgentWorkflowStage::Failed &&
                  snap.state == Tasks::TaskState::Running &&
                  snap.steps.at(0).state == Tasks::TaskStepState::Failed &&
                  snap.detail.contains(QStringLiteral("第 1 步")) &&
                  snap.detail.contains(QStringLiteral("读不到版本文件")) && rig.ledger.planTask() == plan &&
                  rig.tasks.all().size() == 1,
              "AT4 计划步骤失败 → 那一行保持活动、当前步失败、详情写原因", snap.detail);
        rig.ledger.onLoopState(AgentLoop::State::Completed);
        snap = rig.tasks.snapshot(plan);
        check(snap.state == Tasks::TaskState::Failed &&
                  snap.errorSummary.contains(QStringLiteral("第 1 步")) &&
                  snap.errorSummary.contains(QStringLiteral("读不到版本文件")) &&
                  rig.ledger.planTask() == Tasks::invalidTaskId() && rig.tasks.all().size() == 1,
              "AT4 回合结束而工作流仍失败 → 这一行判失败一次并带原因", snap.errorSummary);
    }
    {
        Rig rig;
        rig.approvePlan(twoSteps());
        const Tasks::TaskId plan = rig.ledger.planTask();
        rig.run(callOf(QStringLiteral("s1"), QStringLiteral("mods.setEnabled")), true, true, false);
        check(rig.tasks.snapshot(plan).state == Tasks::TaskState::Cancelled &&
                  rig.tasks.snapshot(plan).detail == QStringLiteral("已拒绝第 1 步，计划未继续。"),
              "AT4 拒绝计划中的一步 → 计划任务已取消", rig.tasks.snapshot(plan).detail);
    }
    {
        Rig rig;
        rig.approvePlan(twoSteps());
        const Tasks::TaskId plan = rig.ledger.planTask();
        rig.ledger.onWorkflowReset();
        check(rig.tasks.snapshot(plan).state == Tasks::TaskState::Cancelled &&
                  rig.tasks.snapshot(plan).detail == QStringLiteral("计划已作废。"),
              "AT4 换会话 / 换模式 → 计划已作废");
    }

    section("AT5. 任务中心取消");
    {
        Rig rig;
        rig.approvePlan(twoSteps());
        const Tasks::TaskId plan = rig.ledger.planTask();
        check(rig.ledger.owns(plan) && rig.ledger.canCancel(plan), "AT5 计划任务可从任务中心取消");
        const Agent::ToolCall finish = callOf(QStringLiteral("c"), QStringLiteral("repair.finish"));
        rig.ledger.onToolStarted(finish);
        rig.ledger.onApprovalRequested(finish);
        check(rig.ledger.canCancel(plan) && rig.tasks.snapshot(plan).capabilities.canCancel,
              "AT5 repair.finish 停在审批卡上（还没开始写盘）时照样能取消");
        rig.committing = true;
        rig.ledger.onApprovalResolved(true);
        check(!rig.ledger.canCancel(plan) && !rig.tasks.snapshot(plan).capabilities.canCancel &&
                  rig.tasks.snapshot(plan).capabilities.cancelBlockedReason ==
                      QStringLiteral("正在写回实例文件，完成后才能取消。"),
              "AT5 提交真正开始写回后不能取消，并说明原因");
        rig.committing = false;
        rig.ledger.onToolFinished(finish, resultOf(true));
        check(rig.ledger.canCancel(plan), "AT5 写回结束后又能取消");
        check(rig.ledger.cancelFromTaskCenter(plan), "AT5 取消成功");
        check(rig.tasks.snapshot(plan).state == Tasks::TaskState::Cancelled &&
                  rig.workflow.stage() == AgentWorkflowStage::Failed &&
                  rig.workflow.failureReason() == QStringLiteral("已在任务中心取消。"),
              "AT5 计划任务已取消，工作流标为失败");
        check(!rig.ledger.cancelFromTaskCenter(plan), "AT5 已收尾的不能再取消");

        const Agent::ToolCall verify = callOf(QStringLiteral("v"), QStringLiteral("mods.verifyFiles"));
        rig.ledger.onToolStarted(verify);
        const Tasks::TaskId standalone = rig.ledger.standaloneTask();
        check(rig.ledger.cancelFromTaskCenter(standalone) &&
                  rig.tasks.snapshot(standalone).state == Tasks::TaskState::Cancelled &&
                  rig.tasks.snapshot(standalone).detail == QStringLiteral("已在任务中心取消。"),
              "AT5 独立任务取消");
        rig.ledger.onToolFinished(verify, resultOf(true));
        check(rig.tasks.snapshot(standalone).state == Tasks::TaskState::Cancelled, "AT5 取消后迟到的结果不改判");
        check(!rig.ledger.owns(12345), "AT5 别人的任务号不认");
    }

    section("AT6. 失败 → 改计划获批 → 同一行换步骤 → 再失败 → 回合结束只一行失败");
    {
        Rig rig;
        rig.approvePlan(twoSteps());
        const Tasks::TaskId plan = rig.ledger.planTask();
        rig.run(disableCall(QStringLiteral("s1"), QStringLiteral("a.jar")), false, false, true,
                QStringLiteral("读不到版本文件"));
        check(rig.workflow.stage() == AgentWorkflowStage::Failed && rig.tasks.all().size() == 1,
              "AT6 第一次失败后工作流停在失败上，任务中心仍只有一行");

        check(rig.amendPlan(amendedSteps(), true), "AT6 workflow.amendPlan 提交并获批");
        Tasks::TaskSnapshot snap = rig.tasks.snapshot(plan);
        check(rig.ledger.planTask() == plan && rig.tasks.all().size() == 1 &&
                  snap.state == Tasks::TaskState::Running && snap.steps.size() == 2 &&
                  snap.steps.at(0).name == QStringLiteral("改禁用与 Sodium 冲突的 b.jar") &&
                  snap.steps.at(0).state == Tasks::TaskStepState::Pending &&
                  snap.detail == QStringLiteral("恢复游戏启动"),
              "AT6 改计划后仍是同一个任务号，步骤表原位换成新计划", snap.steps.isEmpty() ? QString() : snap.steps.at(0).name);

        rig.run(disableCall(QStringLiteral("s2"), QStringLiteral("b.jar")), false, false, true,
                QStringLiteral("写入被拒绝"));
        snap = rig.tasks.snapshot(plan);
        check(rig.workflow.stage() == AgentWorkflowStage::Failed &&
                  snap.state == Tasks::TaskState::Running &&
                  snap.steps.at(0).state == Tasks::TaskStepState::Failed &&
                  snap.detail.contains(QStringLiteral("写入被拒绝")) && rig.tasks.all().size() == 1,
              "AT6 第二次失败仍留在同一行上", snap.detail);

        rig.ledger.onLoopState(AgentLoop::State::Completed);
        snap = rig.tasks.snapshot(plan);
        check(snap.state == Tasks::TaskState::Failed && rig.tasks.all().size() == 1 &&
                  snap.errorSummary.contains(QStringLiteral("读不到版本文件")) &&
                  snap.errorSummary.contains(QStringLiteral("写入被拒绝")) &&
                  snap.errorSummary.count(QLatin1Char('\n')) == 1 &&
                  rig.finished.value(plan) == 1 &&
                  rig.ledger.planTask() == Tasks::invalidTaskId(),
              "AT6 回合结束 → 只有一行失败，原因两条都在，taskFinished 只发一次", snap.errorSummary);
    }

    section("AT7. 拒绝改计划 / 回合出错收尾 / 迟到事件幂等 / 重新交整份计划");
    {
        Rig rig;
        rig.approvePlan(twoSteps());
        const Tasks::TaskId plan = rig.ledger.planTask();
        rig.run(disableCall(QStringLiteral("s1"), QStringLiteral("a.jar")), false, false, true,
                QStringLiteral("读不到版本文件"));

        const Agent::ToolCall amend = callOf(QStringLiteral("amend"), QStringLiteral("workflow.amendPlan"));
        rig.ledger.onToolStarted(amend);
        QString problem;
        check(rig.workflow.canAmendPlan() && rig.workflow.amendPlan(amendedSteps(), &problem),
              "AT7 失败之后可以改计划", problem);
        rig.ledger.onApprovalRequested(amend);
        check(rig.tasks.snapshot(plan).state == Tasks::TaskState::WaitingUser &&
                  rig.tasks.snapshot(plan).detail == QStringLiteral("等待确认"),
              "AT7 改计划卡 → 已有的计划行等待确认");
        rig.ledger.onApprovalResolved(false);
        check(rig.tasks.snapshot(plan).state == Tasks::TaskState::WaitingUser &&
                  rig.tasks.all().size() == 1,
              "AT7 拒绝改计划卡 → 不把换进来的步骤标失败，交给结果那一路收");
        rig.workflow.approvePlan(false);
        rig.ledger.onToolFinished(amend, resultOf(false, QStringLiteral("用户拒绝了修复计划")));
        check(rig.tasks.snapshot(plan).state == Tasks::TaskState::Cancelled &&
                  rig.tasks.snapshot(plan).detail == QStringLiteral("计划已作废。") &&
                  rig.ledger.planTask() == Tasks::invalidTaskId() && rig.tasks.all().size() == 1,
              "AT7 计划作废 → 这一行已取消", rig.tasks.snapshot(plan).detail);
        rig.ledger.onLoopState(AgentLoop::State::Completed);
        rig.ledger.onToolFinished(disableCall(QStringLiteral("s1"), QStringLiteral("a.jar")),
                                  resultOf(false, QStringLiteral("迟到的结果")));
        check(rig.tasks.snapshot(plan).state == Tasks::TaskState::Cancelled && rig.tasks.all().size() == 1,
              "AT7 作废之后迟到的事件不改判");
    }
    {
        Rig rig;
        rig.approvePlan(twoSteps());
        const Tasks::TaskId plan = rig.ledger.planTask();
        rig.run(disableCall(QStringLiteral("s1"), QStringLiteral("a.jar")), false, false, true,
                QStringLiteral("读不到版本文件"));
        Agent::Error error;
        error.message = QStringLiteral("网络中断");
        rig.ledger.onTurnFailed(error);
        Tasks::TaskSnapshot snap = rig.tasks.snapshot(plan);
        check(snap.state == Tasks::TaskState::Failed &&
                  snap.errorSummary.contains(QStringLiteral("读不到版本文件")) &&
                  snap.errorSummary.contains(QStringLiteral("网络中断")) &&
                  rig.ledger.planTask() == Tasks::invalidTaskId() && rig.tasks.all().size() == 1,
              "AT7 回合出错而工作流仍失败 → 这一行判失败一次，步骤原因与回合错误都在",
              snap.errorSummary);
        const QString summary = snap.errorSummary;
        rig.ledger.onTurnFailed(error);
        rig.ledger.onLoopState(AgentLoop::State::Completed);
        rig.ledger.onToolFinished(disableCall(QStringLiteral("s1"), QStringLiteral("a.jar")),
                                  resultOf(false, QStringLiteral("迟到的结果")));
        snap = rig.tasks.snapshot(plan);
        check(snap.state == Tasks::TaskState::Failed && snap.errorSummary == summary &&
                  rig.tasks.all().size() == 1 && rig.finished.value(plan) == 1,
              "AT7 收尾之后迟到的事件幂等，taskFinished 只发一次", snap.errorSummary);

        // 没有活动行时才新建：重新交一份整份计划是新的事情。
        check(rig.approvePlan(twoSteps()), "AT7 重新提交整份计划");
        check(rig.ledger.planTask() != Tasks::invalidTaskId() && rig.ledger.planTask() != plan &&
                  rig.tasks.all().size() == 2,
              "AT7 上一行已收尾 → 新计划另起一行");
    }
    {
        Rig rig;
        rig.approvePlan(twoSteps());
        const Tasks::TaskId plan = rig.ledger.planTask();
        rig.run(disableCall(QStringLiteral("s1"), QStringLiteral("a.jar")), false, false, true,
                QStringLiteral("读不到版本文件"));
        // 活动行还在时重新交整份计划：同样原位换步骤，不另起一行。
        check(rig.approvePlan(amendedSteps()), "AT7 失败后重新提交整份计划并获批");
        Tasks::TaskSnapshot snap = rig.tasks.snapshot(plan);
        check(rig.ledger.planTask() == plan && rig.tasks.all().size() == 1 &&
                  snap.steps.at(0).name == QStringLiteral("改禁用与 Sodium 冲突的 b.jar"),
              "AT7 活动行原位换成新计划的步骤");
        // 同一句原因只记一次。
        rig.run(disableCall(QStringLiteral("s2"), QStringLiteral("b.jar")), false, false, true,
                QStringLiteral("读不到版本文件"));
        rig.ledger.onLoopState(AgentLoop::State::Completed);
        snap = rig.tasks.snapshot(plan);
        check(snap.state == Tasks::TaskState::Failed &&
                  snap.errorSummary.count(QStringLiteral("读不到版本文件")) == 1 &&
                  snap.errorSummary.count(QLatin1Char('\n')) == 0,
              "AT7 同一句原因不重复记", snap.errorSummary);
    }

    section("AT8. 失败后没改计划 → reportBlocked → workflow.finish（needs_user）仍判失败");
    {
        Rig rig;
        rig.approvePlan(twoSteps());
        const Tasks::TaskId plan = rig.ledger.planTask();
        rig.run(disableCall(QStringLiteral("s1"), QStringLiteral("a.jar")), false, false, true,
                QStringLiteral("读不到版本文件"));
        rig.reportBlocked(QStringLiteral("缺少前置模组"));
        Tasks::TaskSnapshot snap = rig.tasks.snapshot(plan);
        check(rig.workflow.stage() == AgentWorkflowStage::Blocked &&
                  snap.state == Tasks::TaskState::Running && rig.tasks.all().size() == 1,
              "AT8 上报受阻后这一行还留着", snap.detail);

        // 只上报受阻、回合就结束：这一行仍等用户处理，不擅自定终态。
        rig.ledger.onLoopState(AgentLoop::State::Completed);
        snap = rig.tasks.snapshot(plan);
        check(snap.state == Tasks::TaskState::WaitingUser &&
                  snap.detail == QStringLiteral("等待在会话中继续") && rig.finished.value(plan) == 0,
              "AT8 直接受阻、回合结束 → 等待在会话中继续", snap.detail);

        rig.ledger.onLoopState(AgentLoop::State::Preparing);
        check(rig.finish(), "AT8 受阻后 workflow.finish 过完成闸（status = needs_user）");
        snap = rig.tasks.snapshot(plan);
        check(snap.state == Tasks::TaskState::Failed &&
                  snap.errorSummary.contains(QStringLiteral("读不到版本文件")) &&
                  rig.ledger.planTask() == Tasks::invalidTaskId() && rig.tasks.all().size() == 1 &&
                  rig.finished.value(plan) == 1,
              "AT8 失败没挽回就收尾 → 不算成功，仍判失败并留全部原因", snap.errorSummary);

        // 收尾之后迟到的事件不再改判，也不重发 taskFinished。
        rig.ledger.onLoopState(AgentLoop::State::Completed);
        rig.ledger.onToolFinished(disableCall(QStringLiteral("s1"), QStringLiteral("a.jar")),
                                  resultOf(false, QStringLiteral("迟到的结果")));
        snap = rig.tasks.snapshot(plan);
        check(snap.state == Tasks::TaskState::Failed && rig.tasks.all().size() == 1 &&
                  rig.finished.value(plan) == 1,
              "AT8 收尾之后迟到的事件不改判", snap.errorSummary);
    }
    {
        Rig rig;
        rig.approvePlan(twoSteps());
        const Tasks::TaskId plan = rig.ledger.planTask();
        rig.run(disableCall(QStringLiteral("s1"), QStringLiteral("a.jar")), false, false, true,
                QStringLiteral("读不到版本文件"));
        check(rig.amendPlan(amendedSteps(), true), "AT8 失败后改计划并获批");
        rig.reportBlocked(QStringLiteral("缺少前置模组"));
        check(rig.finish(), "AT8 改计划之后 workflow.finish 过完成闸");
        Tasks::TaskSnapshot snap = rig.tasks.snapshot(plan);
        check(snap.state == Tasks::TaskState::Succeeded && rig.tasks.all().size() == 1 &&
                  rig.ledger.planTask() == Tasks::invalidTaskId() && rig.finished.value(plan) == 1,
              "AT8 获批的新计划已清掉未恢复失败 → 完成仍算成功", snap.errorSummary);
    }
    {
        // 全新计划从没失败过：受阻收尾照旧算完成。
        Rig rig;
        rig.approvePlan(twoSteps());
        const Tasks::TaskId plan = rig.ledger.planTask();
        rig.reportBlocked(QStringLiteral("缺少前置模组"));
        check(rig.finish(), "AT8 没失败过也能受阻收尾");
        check(rig.tasks.snapshot(plan).state == Tasks::TaskState::Succeeded &&
                  rig.tasks.all().size() == 1,
              "AT8 没失败过的计划受阻收尾 → 已完成");
    }
}
