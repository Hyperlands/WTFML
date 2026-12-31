/**
 * @file AgentWorkflowTests.cpp
 * @brief 工作流状态机：计划校验、批准闸、写步骤必须在计划里、失败即停、完成闸要证据。
 */

#include "Support.hpp"

#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentExecutionController.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentTool.hpp"
#include "agent/AgentWorkflow.hpp"
#include "agent/AgentWorkflowEngine.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QUuid>

#include <memory>
#include <utility>

namespace {

Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-1");
    call.name = name;
    call.arguments = arguments;
    return call;
}

AgentPlanStep stepFor(const QString &tool, const QJsonObject &arguments = {},
                      const QString &reason = QStringLiteral("原因"),
                      bool verify = false) {
    AgentPlanStep step;
    step.tool = tool;
    step.arguments = arguments;
    step.reason = reason;
    step.verify = verify;
    return step;
}

QList<AgentPlanStep> validPlanSteps() {
    return {stepFor(QStringLiteral("mods.setEnabled"),
                    QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                {QStringLiteral("enabled"), false}}),
            stepFor(QStringLiteral("diagnostics.startup"), {}, QStringLiteral("验证启动诊断"), true)};
}

/// 一个只会回固定结果的假引擎，用来验复合层的闸和记账。
class StubEngine final : public AgentToolEngine {
public:
    QString name;
    AgentToolResult last;
    int calls = 0;
    bool approval = false;

    QJsonArray schemas() const override {
        QJsonArray array;
        array.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), name},
                         {QStringLiteral("description"), QStringLiteral("stub")},
                         {QStringLiteral("parameters"), QJsonObject{}}}}});
        return array;
    }
    bool handles(const QString &internalName) const override { return internalName == name; }
    AgentToolResult invoke(const Agent::ToolCall &) override {
        ++calls;
        if (approval) {
            AgentToolResult result;
            result.status = AgentToolResult::Status::ApprovalRequired;
            result.approval = QJsonObject{{QStringLiteral("approvalId"), QStringLiteral("appr-1")}};
            return result;
        }
        return last;
    }
    AgentToolResult resolveApproval(const QString &, bool approved) override {
        // 批准后的结果就用 `last`：这样"计划覆盖这一步之后真的执行了"能被结果内容验出来。
        if (approved && last.status == AgentToolResult::Status::Ok) {
            ++resolved;
            return last;
        }
        AgentToolResult result;
        result.status = approved ? AgentToolResult::Status::Ok : AgentToolResult::Status::Error;
        result.error.kind = approved ? Agent::ErrorKind::Internal : Agent::ErrorKind::ApprovalDenied;
        result.summary = approved ? QStringLiteral("ok") : QStringLiteral("denied");
        return result;
    }
    void cancelPending() override {}
    int resolved = 0;
};

AgentToolResult okResultWithEvidence(const QString &evidenceId) {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = QStringLiteral("读到了");
    result.data = QJsonObject{
        {QStringLiteral("evidence"),
         QJsonArray{QJsonObject{{QStringLiteral("id"), evidenceId},
                                {QStringLiteral("kind"), QStringLiteral("diagnostic")}}}}};
    return result;
}

AgentToolResult failedResult() {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Error;
    result.summary = QStringLiteral("写盘失败");
    result.error.kind = Agent::ErrorKind::ToolError;
    result.error.message = result.summary;
    return result;
}

}  // namespace

void runAgentWorkflowTests() {
    AgentWorkflow workflow;
    workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
    check(workflow.active(), "工作流：唯一的会话一直有工作流，可以提交计划");

    // ---------- 提交计划：字段与工具校验 ----------
    workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
    check(workflow.active(), "工作流：会话定义激活状态机");
    check(!workflow.requiresPlan(), "工作流：不再以计划为写操作前提");

    QString problem;
    check(!workflow.submitPlan(QString(), validPlanSteps(), &problem),
          "工作流：缺目标的计划被拒");
    check(problem.contains(QStringLiteral("目标")), "工作流：缺目标时说清是目标");
    check(!workflow.submitPlan(QStringLiteral("修一下"), {}, &problem),
          "工作流：空步骤计划被拒");
    check(!workflow.submitPlan(QStringLiteral("修一下"),
                               {stepFor(QStringLiteral("no.such.tool")),
                                stepFor(QStringLiteral("diagnostics.startup"), {}, QString(), true)},
                               &problem),
          "工作流：未知工具的计划被拒");
    check(problem.contains(QStringLiteral("最接近的合法工具名")) &&
              problem.contains(QStringLiteral("点号写法")),
          "工作流：未知工具报错列出最近的合法工具并提示点号内部名", problem);
    check(!workflow.submitPlan(
              QStringLiteral("修一下"),
              {stepFor(QStringLiteral("mods.setEnabeld"),
                       QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                   {QStringLiteral("enabled"), false}}),
               stepFor(QStringLiteral("diagnostics.startup"), {}, QString(), true)},
              &problem),
          "工作流：拼错的工具名被拒");
    check(problem.contains(QStringLiteral("mods.setEnabled")) &&
              problem.contains(QStringLiteral("最接近的合法工具名")),
          "工作流：拼错的工具名给出最接近的 3 个合法工具名", problem);
    check(!workflow.submitPlan(
              QStringLiteral("修一下"),
              {stepFor(QStringLiteral("settings.set"),
                       QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.xmx")}}),
               stepFor(QStringLiteral("diagnostics.startup"), {}, QString(), true)},
              &problem),
          "工作流：写步骤缺必填参数时被拒（parameters 校验）");
    check(!workflow.submitPlan(
              QStringLiteral("启动游戏"),
              {stepFor(QStringLiteral("play.no_such_tool"),
                       QJsonObject{{QStringLiteral("instanceId"), QStringLiteral("inst-1")}}),
               stepFor(QStringLiteral("diagnostics.startup"), {}, QString(), true)},
              &problem),
          "工作流：不在白名单的工具被拒");
    check(workflow.stage() == AgentWorkflowStage::Collect, "工作流：计划被拒时状态不变");

    AgentWorkflow launchWorkflow;
    launchWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
    check(launchWorkflow.submitPlan(
              QStringLiteral("关模组后测试启动"),
              {stepFor(QStringLiteral("mods.setEnabled"),
                       QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                   {QStringLiteral("enabled"), false}}),
               stepFor(QStringLiteral("instance.testLaunch"), {}, QStringLiteral("测试启动验证"),
                       true)},
              &problem),
          "工作流：instance.testLaunch 可作为验证步", problem);
    AgentWorkflow repairWorkflow;
    repairWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
    check(repairWorkflow.submitPlan(
              QStringLiteral("事务修复"),
              {stepFor(QStringLiteral("repair.begin"),
                       QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}}),
               stepFor(QStringLiteral("repair.verify"),
                       QJsonObject{{QStringLiteral("transactionId"), QStringLiteral("tx-test")}},
                       QStringLiteral("事务验证"), true)},
              &problem),
          "工作流：repair.verify 可作为验证步", problem);

    // M7：前置 repair.begin 存在时，计划步骤可以省略 workspaceId / transactionId，
    // 执行控制器会按活动事务自动注入，不必再写 $from。
    {
        AgentWorkflow impliedWorkflow;
        impliedWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QString impliedProblem;
        check(impliedWorkflow.submitPlan(
                  QStringLiteral("事务修复"),
                  {stepFor(QStringLiteral("repair.begin"),
                           QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}}),
                   stepFor(QStringLiteral("mods.setEnabled"),
                           QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                       {QStringLiteral("enabled"), false}}),
                   stepFor(QStringLiteral("repair.verify"),
                           QJsonObject{{QStringLiteral("milestone"), QStringLiteral("main_menu")}},
                           QStringLiteral("事务验证"), true)},
                  &impliedProblem),
              "M7：计划步骤省略 workspaceId / transactionId 且前置 repair.begin 时通过校验",
              impliedProblem);
        check(impliedWorkflow.planSteps().size() == 3 &&
                  impliedWorkflow.planSteps().at(2).arguments.value(QStringLiteral("transactionId"))
                      .isUndefined(),
              "M7：校验用占位值不写进计划卡参数");

        AgentWorkflow noBeginWorkflow;
        noBeginWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QString noBeginProblem;
        check(!noBeginWorkflow.submitPlan(
                  QStringLiteral("事务修复"),
                  {stepFor(QStringLiteral("mods.setEnabled"),
                           QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                       {QStringLiteral("enabled"), false}}),
                   stepFor(QStringLiteral("repair.verify"),
                           QJsonObject{{QStringLiteral("milestone"), QStringLiteral("main_menu")}},
                           QStringLiteral("事务验证"), true)},
                  &noBeginProblem),
              "M7：没有前置 repair.begin 时省略 transactionId 仍被拒");
    }

    // M7：amendPlan 越界引用报错带已完成步数与可用索引范围。
    {
        AgentWorkflow rangeWorkflow;
        rangeWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        const QJsonObject writeArgs{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                    {QStringLiteral("enabled"), false}};
        QString rangeProblem;
        check(rangeWorkflow.submitPlan(
                  QStringLiteral("改计划引用范围"),
                  {stepFor(QStringLiteral("mods.setEnabled"), writeArgs),
                   stepFor(QStringLiteral("diagnostics.startup"), {}, QStringLiteral("验证"), true)},
                  &rangeProblem),
              "M7 amend：夹具计划可提交", rangeProblem);
        rangeWorkflow.approvePlan(true);
        rangeWorkflow.recordResult(callFor(QStringLiteral("mods.setEnabled"), writeArgs),
                                   okResultWithEvidence(QStringLiteral("E1")));
        AgentPlanStep badStep = stepFor(
            QStringLiteral("repair.verify"),
            QJsonObject{{QStringLiteral("transactionId"),
                         QJsonObject{{QStringLiteral("$from"),
                                      QStringLiteral("step:2.result.data.transactionId")}}},
                        {QStringLiteral("milestone"), QStringLiteral("main_menu")}},
            QStringLiteral("验证"), true);
        check(!rangeWorkflow.amendPlan({badStep}, &rangeProblem),
              "M7 amend：越界引用被拒");
        check(rangeProblem.contains(QStringLiteral("已完成 1 步")) &&
                  rangeProblem.contains(QStringLiteral("索引 1")) &&
                  rangeProblem.contains(QStringLiteral("0–0")) &&
                  rangeProblem.contains(QStringLiteral("合法引用范围")) &&
                  rangeProblem.contains(QStringLiteral("step:0.result.data.transactionId")) &&
                  rangeProblem.contains(QStringLiteral("{\"$from\":")),
              "M7 amend：越界报错附已完成步数、可用索引范围与改写后的完整示例", rangeProblem);
    }

    // Part D：amendPlan 缺验证步时活动事务下自动补 repair.verify，否则报错带修正模板。
    {
        const QString instanceId =
            QStringLiteral("d-amend-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        AgentRepairTransactionStore store;
        AgentRepairTransactionRecord tx;
        tx.id = AgentRepairTransactionStore::newId();
        tx.instanceId = instanceId;
        tx.workspaceId = QStringLiteral("ws-d-amend");
        tx.state = QStringLiteral("ready");
        tx.baseline = QJsonObject{{QStringLiteral("mods/a.jar"), QStringLiteral("hash")}};
        QString txProblem;
        check(store.create(tx, &txProblem), "D amend：活动事务夹具创建", txProblem);

        const QJsonObject writeArgs{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                    {QStringLiteral("enabled"), false}};
        const QJsonObject verifyArgs{{QStringLiteral("transactionId"), QStringLiteral("tx-d-amend")}};
        const auto setupFailed = [&](AgentWorkflow *wf, const QString &id) {
            wf->setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
            wf->setInstanceId(id);
            QString p;
            const bool submitted = wf->submitPlan(
                QStringLiteral("改计划缺验证"),
                {stepFor(QStringLiteral("repair.begin"),
                         QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}}),
                 stepFor(QStringLiteral("mods.setEnabled"), writeArgs),
                 stepFor(QStringLiteral("repair.verify"), verifyArgs, QStringLiteral("验证"), true)},
                &p);
            wf->approvePlan(true);
            wf->recordResult(
                callFor(QStringLiteral("repair.begin"),
                        QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}}),
                okResultWithEvidence(QStringLiteral("E1")));
            wf->recordResult(callFor(QStringLiteral("mods.setEnabled"), writeArgs), failedResult());
            return submitted && wf->stage() == AgentWorkflowStage::Failed &&
                   wf->nextStepIndex() == 1;
        };

        AgentWorkflow autoFill;
        check(setupFailed(&autoFill, instanceId),
              "D amend：夹具在工作流 Failed 且第 1 步已完成");
        QString amendProblem;
        check(autoFill.amendPlan({stepFor(QStringLiteral("mods.setEnabled"), writeArgs)},
                                 &amendProblem),
              "D amend：缺验证步且有活动事务时自动补一步", amendProblem);
        const QList<AgentPlanStep> filled = autoFill.planSteps();
        check(filled.size() == 3 && filled.constLast().tool == QStringLiteral("repair.verify") &&
                  filled.constLast().verify &&
                  filled.constLast().deferredArguments.value(QStringLiteral("transactionId"))
                          .toObject()
                          .value(QStringLiteral("$from"))
                          .toString() == QStringLiteral("step:0.result.data.transactionId"),
              "D amend：自动补的 repair.verify 用 step:0 的 transactionId 引用",
              QString::number(filled.size()));

        AgentWorkflow noTx;
        const QString noTxId = QStringLiteral("d-amend-none-") +
                               QUuid::createUuid().toString(QUuid::WithoutBraces);
        check(setupFailed(&noTx, noTxId), "D amend 无事务夹具：工作流 Failed");
        QString noTxProblem;
        check(!noTx.amendPlan({stepFor(QStringLiteral("mods.setEnabled"), writeArgs)}, &noTxProblem),
              "D amend：无活动事务时不擅自补验证步");
        check(noTxProblem.contains(QStringLiteral("repair.verify")) &&
                  noTxProblem.contains(QStringLiteral("\"$from\":\"step:0.result.data.transactionId\"")) &&
                  noTxProblem.contains(QStringLiteral("\"verify\":true")),
              "D amend：缺验证步的报错带可复制的修正模板", noTxProblem);

        // PR1：纯回滚收尾 amendPlan 不注入自动验证步，执行完毕退回 Collect 且保留证据。
        AgentWorkflow rollbackOnly;
        check(setupFailed(&rollbackOnly, instanceId), "PR1 amend 回滚夹具：工作流 Failed");
        QString rbProblem;
        const QJsonObject rbArgs{{QStringLiteral("transactionId"), tx.id},
                                 {QStringLiteral("action"), QStringLiteral("rollback")}};
        check(rollbackOnly.amendPlan({stepFor(QStringLiteral("repair.finish"), rbArgs)},
                                     &rbProblem),
              "PR1 amend：纯 repair.finish(rollback) 通过校验", rbProblem);
        check(rollbackOnly.planSteps().size() == 2 &&
                  rollbackOnly.planSteps().constLast().tool == QStringLiteral("repair.finish"),
              "PR1 amend：纯 repair.finish(rollback) 不注入 repair.verify",
              QString::number(rollbackOnly.planSteps().size()));
        rollbackOnly.approvePlan(true);
        rollbackOnly.recordResult(callFor(QStringLiteral("repair.finish"), rbArgs),
                                  okResultWithEvidence(QStringLiteral("E-RB")));
        check(rollbackOnly.stage() == AgentWorkflowStage::Collect &&
                  rollbackOnly.planSteps().isEmpty() &&
                  rollbackOnly.evidenceIds().contains(QStringLiteral("E-RB")),
              "PR1 amend：纯回滚执行成功后退回 Collect 并保留证据");

        AgentWorkflow recoverOnly;
        check(setupFailed(&recoverOnly, instanceId), "PR1 amend recover 夹具：工作流 Failed");
        const QJsonObject recArgs{{QStringLiteral("transactionId"), tx.id},
                                  {QStringLiteral("action"), QStringLiteral("rollback")}};
        check(recoverOnly.amendPlan({stepFor(QStringLiteral("repair.recover"), recArgs)},
                                    &rbProblem) &&
                  recoverOnly.planSteps().size() == 2 &&
                  recoverOnly.planSteps().constLast().tool == QStringLiteral("repair.recover"),
              "PR1 amend：纯 repair.recover(rollback) 不注入验证步", rbProblem);

        AgentWorkflow freshRollback;
        freshRollback.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QString freshProblem;
        check(!freshRollback.submitPlan(QStringLiteral("纯回滚新计划"),
                                        {stepFor(QStringLiteral("repair.finish"), rbArgs)},
                                        &freshProblem),
              "PR1 submitPlan：全新计划只有 repair.finish(rollback) 仍被拒");
    }

    // Part D：直接调用带 $from 占位符被拒；workflow.finish 列出已完成与还差的步骤。
    {
        StubEngine writeStub;
        writeStub.name = QStringLiteral("fs.write");
        writeStub.last = okResultWithEvidence(QStringLiteral("E1"));
        AgentExecutionController controller;
        controller.setEngine(&writeStub);
        controller.beginIncident();
        const AgentToolResult direct = controller.invoke(callFor(
            QStringLiteral("fs.write"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("content"), QStringLiteral("body")},
                        {QStringLiteral("workspaceId"),
                         QJsonObject{{QStringLiteral("$from"),
                                      QStringLiteral("step:0.result.data.workspaceId")}}}}));
        check(direct.status == AgentToolResult::Status::Error &&
                  direct.summary.contains(QStringLiteral("占位符仅在计划步骤中由启动器解析")) &&
                  direct.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("missing_required_context") &&
                  writeStub.calls == 0,
              "D：直接调用带 $from 占位符被拒，不当字面值派发", direct.summary);

        AgentWorkflow finishFlow;
        finishFlow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        const QJsonObject writeArgs{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                    {QStringLiteral("enabled"), false}};
        QString finishProblem;
        check(finishFlow.submitPlan(
                  QStringLiteral("补全计划"),
                  {stepFor(QStringLiteral("mods.setEnabled"), writeArgs),
                   stepFor(QStringLiteral("diagnostics.startup"), {}, QStringLiteral("验证"), true)},
                  &finishProblem),
              "D finish 夹具：计划可提交", finishProblem);
        finishFlow.approvePlan(true);
        finishFlow.recordResult(callFor(QStringLiteral("mods.setEnabled"), writeArgs),
                                okResultWithEvidence(QStringLiteral("E2")));
        check(!finishFlow.canFinish(&finishProblem),
              "D finish：计划未执行完被拒");
        check(finishProblem.contains(QStringLiteral("已完成 1 步")) &&
                  finishProblem.contains(QStringLiteral("第 1 步 mods.setEnabled")) &&
                  finishProblem.contains(QStringLiteral("第 2 步 diagnostics.startup")) &&
                  finishProblem.contains(QStringLiteral("还差")),
              "D finish：拒绝理由列出已完成与还差的步骤", finishProblem);
    }

    check(!workflow.submitPlan(QStringLiteral("修一下"),
                               {stepFor(QStringLiteral("mods.setEnabled"),
                                        QJsonObject{{QStringLiteral("fileName"),
                                                     QStringLiteral("a.jar")},
                                                    {QStringLiteral("enabled"), false}})},
                               &problem),
          "工作流：没有验证步的计划被拒");
    check(problem.contains(QStringLiteral("验证")), "工作流：缺验证步时说清");
    check(problem.contains(QStringLiteral("repair.verify")) &&
              problem.contains(QStringLiteral("\"$from\":\"step:0.result.data.transactionId\"")) &&
              problem.contains(QStringLiteral("\"verify\":true")),
          "工作流：缺验证步的报错给出可复制的修正模板", problem);
    check(!workflow.submitPlan(QStringLiteral("修一下"),
                               {stepFor(QStringLiteral("logs.tail")),
                                stepFor(QStringLiteral("logs.tail"), {}, QString(), true)},
                               &problem),
          "工作流：只有只读步骤的计划被拒（没有修复步骤）");
    check(!workflow.submitPlan(
              QStringLiteral("修一下"),
              {stepFor(QStringLiteral("mods.setEnabled"),
                       QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                   {QStringLiteral("enabled"), false}}),
               stepFor(QStringLiteral("fs.write"),
                       QJsonObject{{QStringLiteral("path"), QStringLiteral("options.txt")},
                                   {QStringLiteral("content"), QStringLiteral("x")}},
                       QStringLiteral("写"), true)},
              &problem),
          "工作流：验证步本身是写操作时被拒");

    check(workflow.submitPlan(QStringLiteral("关掉冲突模组"), validPlanSteps(), &problem),
          "工作流：合法计划通过校验", problem);
    check(workflow.stage() == AgentWorkflowStage::AwaitPlanApproval,
          "工作流：通过校验后等审批");
    check(!workflow.planApproved(), "工作流：提交 ≠ 批准");

    // ---------- 计划卡 ----------
    AgentWorkflowEngine engine(&workflow);
    Agent::ToolCall submit;
    submit.id = QStringLiteral("c1");
    submit.name = QStringLiteral("workflow.submitPlan");
    submit.arguments = QJsonObject{
        {QStringLiteral("goal"), QStringLiteral("关掉冲突模组")},
        {QStringLiteral("steps"),
         QJsonArray{QJsonObject{{QStringLiteral("tool"), QStringLiteral("mods.setEnabled")},
                                {QStringLiteral("arguments"),
                                 QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                             {QStringLiteral("enabled"), false}}},
                                {QStringLiteral("reason"), QStringLiteral("先停掉它")}},
                    QJsonObject{{QStringLiteral("tool"), QStringLiteral("diagnostics.startup")},
                                {QStringLiteral("reason"), QStringLiteral("看诊断")},
                                {QStringLiteral("verify"), true}}}}};
    AgentToolResult planResult = engine.invoke(submit);
    check(planResult.status == AgentToolResult::Status::ApprovalRequired,
          "工作流：提交计划要计划卡审批");
    check(planResult.approval.contains(QStringLiteral("plan")), "工作流：计划卡带结构化计划");
    const QString approvalId = planResult.approval.value(QStringLiteral("approvalId")).toString();
    const AgentToolResult denied = engine.resolveApproval(approvalId, false);
    check(denied.error.kind == Agent::ErrorKind::ApprovalDenied, "工作流：拒绝计划");
    check(workflow.stage() == AgentWorkflowStage::Collect, "工作流：拒绝后计划作废");

    // 重新提交并批准
    planResult = engine.invoke(submit);
    const QString approvedId = planResult.approval.value(QStringLiteral("approvalId")).toString();
    const AgentToolResult approved = engine.resolveApproval(approvedId, true);
    check(approved.status == AgentToolResult::Status::Ok, "工作流：批准计划");
    check(workflow.planApproved(), "工作流：批准后 planApproved");
    check(workflow.stage() == AgentWorkflowStage::Execute, "工作流：批准后进入执行阶段");

    // ---------- 计划卡：逐次清单那几步在批准前就标出来 ----------
    {
        AgentWorkflow listed;
        listed.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentWorkflowEngine listedEngine(&listed);
        const QJsonObject javaStep{{QStringLiteral("tool"), QStringLiteral("settings.set")},
                                   {QStringLiteral("arguments"),
                                    QJsonObject{{QStringLiteral("key"), QStringLiteral("java.path")},
                                                {QStringLiteral("value"), QStringLiteral("java.exe")}}},
                                   {QStringLiteral("reason"), QStringLiteral("换 Java")}};
        const QJsonObject backupStep{
            {QStringLiteral("tool"), QStringLiteral("backup.restore")},
            {QStringLiteral("arguments"),
             QJsonObject{{QStringLiteral("backupId"), QStringLiteral("bk-1")}}},
            {QStringLiteral("reason"), QStringLiteral("恢复备份")}};
        const QJsonObject verifyStep{{QStringLiteral("tool"), QStringLiteral("diagnostics.startup")},
                                     {QStringLiteral("reason"), QStringLiteral("验证")},
                                     {QStringLiteral("verify"), true}};
        const QJsonObject submitListed{
            {QStringLiteral("goal"), QStringLiteral("换 Java 再恢复备份")},
            {QStringLiteral("steps"), QJsonArray{javaStep, backupStep, verifyStep}}};
        const AgentToolResult card =
            listedEngine.invoke(callFor(QStringLiteral("workflow.submitPlan"), submitListed));
        const QJsonArray confirmEach =
            card.approval.value(QStringLiteral("confirmEachTime")).toArray();
        check(card.approval.value(QStringLiteral("target")).toString().isEmpty(),
              "计划卡：没设实例名时 target 为空，不露内部模式名",
              card.approval.value(QStringLiteral("target")).toString());
        AgentWorkflow namedFlow;
        namedFlow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentWorkflowEngine namedEngine(&namedFlow);
        namedEngine.setInstanceNameProvider([] { return QStringLiteral("机械动力 Create"); });
        const AgentToolResult named =
            namedEngine.invoke(callFor(QStringLiteral("workflow.submitPlan"), submitListed));
        check(named.approval.value(QStringLiteral("target")).toString() == QStringLiteral("机械动力 Create"),
              "计划卡：target 是锁定实例的显示名",
              named.approval.value(QStringLiteral("target")).toString());
        check(card.status == AgentToolResult::Status::ApprovalRequired && confirmEach.size() == 3,
              "计划卡：每一步都带 confirmEachTime，与 plan.steps 同序同长",
              QString::fromUtf8(QJsonDocument(confirmEach).toJson(QJsonDocument::Compact)));
        check(confirmEach.at(0).toBool() && confirmEach.at(1).toBool() &&
                  !confirmEach.at(2).toBool(),
              "计划卡：逐次清单里的步骤标 confirmEachTime，其余不标",
              QString::fromUtf8(QJsonDocument(confirmEach).toJson(QJsonDocument::Compact)));
    }

    // ---------- 复合闸：计划内的步骤一次批准覆盖，计划外照旧逐次确认 ----------
    StubEngine fileEngine;
    fileEngine.name = QStringLiteral("mods.setEnabled");
    fileEngine.last = okResultWithEvidence(QStringLiteral("E9"));
    fileEngine.approval = true;  // 引擎自己也要一次审批，由复合层按计划覆盖
    StubEngine readEngine;
    readEngine.name = QStringLiteral("diagnostics.startup");
    readEngine.last = okResultWithEvidence(QStringLiteral("E1"));
    StubEngine settingsEngine;
    settingsEngine.name = QStringLiteral("settings.set");
    settingsEngine.last = okResultWithEvidence(QStringLiteral("E2"));
    settingsEngine.approval = true;

    AgentCompositeToolEngine composite;
    composite.addEngine(&fileEngine);
    composite.addEngine(&readEngine);
    composite.addEngine(&settingsEngine);
    composite.addEngine(&engine);
    composite.setWorkflow(&workflow);

    AgentToolResult gated = composite.invoke(callFor(QStringLiteral("settings.set"),
                                                     QJsonObject{{QStringLiteral("key"),
                                                                  QStringLiteral("memory.xmx")},
                                                                 {QStringLiteral("value"),
                                                                  QStringLiteral("3072")}}));
    // 计划第一步是 mods.setEnabled：这一发是计划外，照旧逐次确认。
    check(gated.status == AgentToolResult::Status::ApprovalRequired,
          "工作流：计划外的写工具逐次确认");
    check(settingsEngine.resolved == 0, "工作流：计划外的写工具没有被自动批准");

    gated = composite.invoke(callFor(QStringLiteral("mods.setEnabled"),
                                     QJsonObject{{QStringLiteral("fileName"),
                                                  QStringLiteral("a.jar")},
                                                 {QStringLiteral("enabled"), false}}));
    check(fileEngine.calls == 1 && fileEngine.resolved == 1,
          "工作流：计划内的写工具由计划批准覆盖，不再弹卡");
    check(workflow.evidenceIds().contains(QStringLiteral("E9")), "工作流：执行结果进证据账");
    check(workflow.statusJson().value(QStringLiteral("executedSteps")).toInt() == 1,
          "工作流：执行步数推进");
    Agent::ToolCall resubmitted = submit;
    resubmitted.arguments.insert(QStringLiteral("goal"), QStringLiteral("复核冲突模组"));
    const AgentToolResult repeated = composite.invoke(resubmitted);
    check(repeated.status == AgentToolResult::Status::Ok &&
              repeated.data.value(QStringLiteral("reusedRepeat")).toBool() &&
              workflow.planApproved() && workflow.nextStepIndex() == 1 && fileEngine.calls == 1,
          "#163 重复提交同一计划时保留已批准的进度");

    // ---------- 跳过验证步再写：不算这一步，也不推进步号 ----------
    gated = composite.invoke(callFor(QStringLiteral("mods.setEnabled"),
                                     QJsonObject{{QStringLiteral("fileName"),
                                                  QStringLiteral("b.jar")},
                                                 {QStringLiteral("enabled"), false}}));
    check(gated.status == AgentToolResult::Status::ApprovalRequired,
          "工作流：不是当前这一步的写工具按计划外逐次确认（不能跳步）");
    check(workflow.nextStepIndex() == 1, "工作流：计划外的写不推进步号",
          QString::number(workflow.nextStepIndex()));
    check(fileEngine.resolved == 1, "工作流：跳步的写没有被自动批准");
    composite.cancelPending();

    // ---------- 失败即停 ----------
    readEngine.last = failedResult();
    gated = composite.invoke(callFor(QStringLiteral("diagnostics.startup")));
    check(gated.status == AgentToolResult::Status::Error, "工作流：失败步骤原样回错误");
    check(workflow.stage() == AgentWorkflowStage::Failed, "工作流：失败后阶段转 Failed");
    check(!workflow.canFinish(&problem), "工作流：失败后不能报完成");
    check(problem.contains(QStringLiteral("失败")), "工作流：失败原因说得出来");
    gated = composite.invoke(callFor(QStringLiteral("settings.set"),
                                     QJsonObject{{QStringLiteral("key"),
                                                  QStringLiteral("memory.xmx")},
                                                 {QStringLiteral("value"),
                                                  QStringLiteral("4096")}}));
    check(gated.status == AgentToolResult::Status::Error, "工作流：失败后写工具继续被拒");
    // 已失败不是「参数错」也不是「看不懂」：缺的是重开一条路这一步。码要能封住重放同一发，
    // 又不能让模型以为这个工具坏了 —— 提示里已经写了「重新提交计划」。
    check(gated.data.value(QStringLiteral("errorCode")).toString() ==
              QStringLiteral("missing_required_context"),
          "工作流：已失败后写工具的错误码是 missing_required_context",
          gated.data.value(QStringLiteral("errorCode")).toString());
    // #304：拒绝的理由要说清“哪一步失败、失败摘要、现在能做什么”，而不是只说不能写。
    check(gated.summary.contains(QStringLiteral("第 2 步")) &&
              gated.summary.contains(QStringLiteral("workflow.amendPlan")) &&
              gated.summary.contains(QStringLiteral("repair.finish")),
          "★ 工作流：已失败后写工具的拒绝理由写明失败的步骤与两条出路",
          gated.summary);
    check(workflow.failureReason().contains(QStringLiteral("第 2 步")),
          "★ 工作流：失败原因记下是第几步", workflow.failureReason());

    // ---------- #304：改剩下的步骤，已执行的步与证据留着 ----------
    {
        check(workflow.canAmendPlan(), "★ 改计划：失败之后还能改（还没收尾）");
        const int executedBefore = workflow.nextStepIndex();
        QList<AgentPlanStep> remaining{
            stepFor(QStringLiteral("mods.setEnabled"),
                    QJsonObject{{QStringLiteral("fileName"), QStringLiteral("b.jar")},
                                {QStringLiteral("enabled"), false}}),
            stepFor(QStringLiteral("diagnostics.startup"), {}, QStringLiteral("验证改动"), true)};
        QString amendProblem;
        check(workflow.amendPlan(remaining, &amendProblem),
              "★ 改计划：只换未执行的步骤成功", amendProblem);
        check(workflow.stage() == AgentWorkflowStage::AwaitPlanApproval &&
                  !workflow.planApproved(),
              "★ 改计划：改完回到待批准（新步骤要再点一次头）");
        const QList<AgentPlanStep> steps = workflow.planSteps();
        check(steps.size() == executedBefore + remaining.size() &&
                  workflow.nextStepIndex() == executedBefore &&
                  steps.at(executedBefore).tool == QStringLiteral("mods.setEnabled"),
              "★ 改计划：已执行的步骤与步号原样保留，新步骤接在后面",
              QString::number(steps.size()));
        check(!workflow.evidenceIds().isEmpty(),
              "★ 改计划：证据不动（同一个事务里接着做）");

        workflow.approvePlan(true);
        StubEngine amendFileEngine;
        amendFileEngine.name = QStringLiteral("mods.setEnabled");
        amendFileEngine.last = okResultWithEvidence(QStringLiteral("E10"));
        AgentCompositeToolEngine amendComposite;
        amendComposite.addEngine(&amendFileEngine);
        amendComposite.addEngine(&readEngine);
        amendComposite.setWorkflow(&workflow);
        const AgentToolResult gated2 = amendComposite.invoke(callFor(
            QStringLiteral("mods.setEnabled"),
            QJsonObject{{QStringLiteral("fileName"), QStringLiteral("b.jar")},
                        {QStringLiteral("enabled"), false}}));
        check(gated2.status == AgentToolResult::Status::Ok && amendFileEngine.calls == 1 &&
                  workflow.nextStepIndex() == executedBefore + 1,
              "★ 改计划：批准之后新步骤按计划覆盖执行，步号继续往下走",
              gated2.summary);
    }

    // ---------- 阶段 C：失败后 repair.finish(rollback) 解锁 ----------
    {
        AgentWorkflow wf;
        wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        const QJsonObject beginArgs{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
        const QJsonObject finishArgs{{QStringLiteral("transactionId"), QStringLiteral("tx-rollback")},
                                     {QStringLiteral("action"), QStringLiteral("rollback")}};
        QString problem;
        check(wf.submitPlan(QStringLiteral("失败后回滚"),
                            {stepFor(QStringLiteral("repair.begin"), beginArgs),
                             stepFor(QStringLiteral("diagnostics.startup"), {}, QStringLiteral("验证"), true)},
                            &problem),
              "阶段 C 夹具：计划可提交", problem);
        wf.approvePlan(true);
        wf.recordResult(callFor(QStringLiteral("repair.begin"), beginArgs),
                        okResultWithEvidence(QStringLiteral("E1")));
        // 第 2 步（验证）失败：工作流停在 Failed，写工具全被闸住。
        wf.recordResult(callFor(QStringLiteral("diagnostics.startup")), failedResult());
        check(wf.stage() == AgentWorkflowStage::Failed, "阶段 C 夹具：失败后停在 Failed");

        StubEngine finishEngine;
        finishEngine.name = QStringLiteral("repair.finish");
        finishEngine.last = okResultWithEvidence(QStringLiteral("E2"));
        AgentCompositeToolEngine composite;
        composite.addEngine(&finishEngine);
        composite.setWorkflow(&wf);
        const AgentToolResult rolled = composite.invoke(
            callFor(QStringLiteral("repair.finish"), finishArgs));
        check(rolled.status == AgentToolResult::Status::Ok &&
                  wf.stage() == AgentWorkflowStage::Collect && !wf.planApproved() &&
                  wf.planSteps().isEmpty() && wf.failureReason().isEmpty(),
              "阶段 C：事务回滚成功后工作流回到 Collect，失败的计划作废",
              wf.stageName());

        // 回到 Collect 之后写工具不再被「计划已停在这一步」拦着。
        StubEngine beginEngine;
        beginEngine.name = QStringLiteral("repair.begin");
        beginEngine.last = okResultWithEvidence(QStringLiteral("E3"));
        composite.addEngine(&beginEngine);
        const AgentToolResult rebegun = composite.invoke(callFor(QStringLiteral("repair.begin"), beginArgs));
        check(rebegun.status == AgentToolResult::Status::Ok && beginEngine.calls == 1,
              "阶段 C：回滚之后 repair.begin 不再被工作流闸拦", rebegun.summary);
        // 证据不跟着清：回滚之后报告仍要引它们。
        check(wf.evidenceIds().contains(QStringLiteral("E1")),
              "阶段 C：回滚不丢已经采到的证据");
    }

    // ---------- #500：Auto-safe 自动回滚之后回到 Collect ----------
    {
        const QJsonObject beginArgs{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
        const QJsonObject verifyArgs{{QStringLiteral("transactionId"), QStringLiteral("tx-auto")}};
        const auto planWithVerify = [&beginArgs, &verifyArgs] {
            return QList<AgentPlanStep>{
                stepFor(QStringLiteral("repair.begin"), beginArgs),
                stepFor(QStringLiteral("repair.verify"), verifyArgs)};
        };
        AgentToolResult verifyFailed;
        verifyFailed.status = AgentToolResult::Status::Error;
        verifyFailed.summary = QStringLiteral("事务验证未达到目标");
        verifyFailed.error.kind = Agent::ErrorKind::ToolError;
        verifyFailed.error.message = verifyFailed.summary;
        verifyFailed.data = QJsonObject{
            {QStringLiteral("errorCode"), QStringLiteral("verification_failed")},
            {QStringLiteral("transactionState"), QStringLiteral("rolled_back")},
            {QStringLiteral("autoRollback"),
             QJsonObject{{QStringLiteral("ok"), true},
                         {QStringLiteral("transactionId"), QStringLiteral("tx-auto")}}}};

        AgentWorkflow rolled;
        rolled.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QString problem;
        check(rolled.submitPlan(QStringLiteral("验证失败自动回滚"), planWithVerify(), &problem),
              "#500 夹具：自动回滚的计划可提交", problem);
        rolled.approvePlan(true);
        rolled.recordResult(callFor(QStringLiteral("repair.begin"), beginArgs),
                            okResultWithEvidence(QStringLiteral("E1")));
        rolled.recordResult(callFor(QStringLiteral("repair.verify"), verifyArgs), verifyFailed);
        check(rolled.stage() == AgentWorkflowStage::Collect && !rolled.planApproved() &&
                  rolled.planSteps().isEmpty() && rolled.failureReason().isEmpty() &&
                  rolled.evidenceIds().contains(QStringLiteral("E1")),
              "#500：验证失败且事务已自动回滚，工作流回到 Collect（不再建议再调 repair.finish）",
              rolled.stageName());

        // 回滚没成功（`autoRollback.ok` 为假）：事务还在，照失败处理。
        AgentWorkflow kept;
        kept.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        check(kept.submitPlan(QStringLiteral("验证失败保留现场"), planWithVerify(), &problem),
              "#500 夹具：保留现场的计划可提交", problem);
        kept.approvePlan(true);
        kept.recordResult(callFor(QStringLiteral("repair.begin"), beginArgs),
                          okResultWithEvidence(QStringLiteral("E2")));
        AgentToolResult keptFailed = verifyFailed;
        keptFailed.data.insert(QStringLiteral("autoRollback"),
                               QJsonObject{{QStringLiteral("ok"), false}});
        keptFailed.data.insert(QStringLiteral("transactionState"), QStringLiteral("failed"));
        kept.recordResult(callFor(QStringLiteral("repair.verify"), verifyArgs), keptFailed);
        check(kept.stage() == AgentWorkflowStage::Failed,
              "#500：自动回滚没成功时仍停在 Failed", kept.stageName());
    }

    // ---------- 完成闸：证据 + 计划 + 验证 ----------
    AgentWorkflow second;
    // #317 E3：崩溃处置要有「拿到现场」这一步，要求的工具从技能挪到了处置上。
    second.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
    second.setCrashKey(QStringLiteral("inst-1|crash.txt|2026-01-01T00:00:00Z"));
    check(!second.readOnly(), "工作流：会话定义不是只读模式");
    check(!second.requiresPlan(), "工作流：会话定义不需要计划");
    AgentWorkflowEngine secondEngine(&second);
    Agent::ToolCall finish;
    finish.id = QStringLiteral("c2");
    finish.name = QStringLiteral("workflow.finish");
    finish.arguments = QJsonObject{{QStringLiteral("report"), QStringLiteral("都正常")}};
    AgentToolResult finishResult = secondEngine.invoke(finish);
    check(finishResult.status == AgentToolResult::Status::Error,
          "工作流：没有任何证据时报完成被拒");
    check(finishResult.summary.contains(QStringLiteral("diagnostics.crash")),
          "工作流：崩溃处置缺现场时点名要调哪个诊断工具");

    StubEngine snapshotStub;
    snapshotStub.name = QStringLiteral("diagnostics.crashSnapshot");
    snapshotStub.last = okResultWithEvidence(QStringLiteral("E1"));
    AgentCompositeToolEngine secondComposite;
    secondComposite.addEngine(&snapshotStub);
    secondComposite.addEngine(&secondEngine);
    secondComposite.setWorkflow(&second);
    secondComposite.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
    finishResult = secondEngine.invoke(finish);
    check(finishResult.status == AgentToolResult::Status::Ok,
          "工作流：有证据且跑过诊断后可以报完成", finishResult.summary);
    check(finishResult.data.value(QStringLiteral("status")).toString() == QStringLiteral("fixed") &&
              !finishResult.data.contains(QStringLiteral("rootCause")) &&
              finishResult.data.value(QStringLiteral("evidenceIds")).toArray() ==
                  QJsonArray{QStringLiteral("E1")},
          "工作流：workflow.finish 不填可选字段时沿用默认 status 与工作流证据");
    check(second.stage() == AgentWorkflowStage::Report, "工作流：完成后阶段是 report");

    // ---------- workflow.finish 结构化可选参数（rootCause / status / evidenceIds）----------
    const auto makeReadyWorkflow = []() {
        auto wf = std::make_unique<AgentWorkflow>();
        wf->setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        wf->recordResult(callFor(QStringLiteral("diagnostics.startup")),
                         okResultWithEvidence(QStringLiteral("E1")));
        return wf;
    };

    const QStringList allowedStatuses{QStringLiteral("fixed_verified"),
                                      QStringLiteral("fixed_unverified"),
                                      QStringLiteral("mitigated"),
                                      QStringLiteral("not_fixed"),
                                      QStringLiteral("needs_user")};
    for (int i = 0; i < allowedStatuses.size(); ++i) {
        auto wf = makeReadyWorkflow();
        AgentWorkflowEngine wfEngine(wf.get());
        const QString cause = i == 0 ? QStringLiteral("DUPLICATE_MOD") : QStringLiteral("unknown");
        const QString claimed = allowedStatuses.at(i);
        const QString expectedStatus =
            claimed == QStringLiteral("fixed_verified") ? QStringLiteral("fixed") : claimed;
        const QJsonArray passedIds{QStringLiteral("E1"), QStringLiteral("E999")};
        const AgentToolResult ok = wfEngine.invoke(callFor(
            QStringLiteral("workflow.finish"),
            QJsonObject{{QStringLiteral("report"), QStringLiteral("完成总结")},
                        {QStringLiteral("unresolved"), QStringLiteral("无")},
                        {QStringLiteral("rootCause"), cause},
                        {QStringLiteral("status"), claimed},
                        {QStringLiteral("evidenceIds"), passedIds}}));
        check(ok.status == AgentToolResult::Status::Ok &&
                  ok.data.value(QStringLiteral("rootCause")).toString() == cause &&
                  ok.data.value(QStringLiteral("status")).toString() == expectedStatus &&
                  ok.data.value(QStringLiteral("claimedStatus")).toString() == claimed &&
                  ok.data.value(QStringLiteral("evidenceIds")).toArray() ==
                      QJsonArray{QStringLiteral("E1")} &&
                  ok.data.value(QStringLiteral("citedEvidenceIds")).toArray() ==
                      QJsonArray{QStringLiteral("E1")} &&
                  ok.data.value(QStringLiteral("unknownEvidenceIds")).toArray() ==
                      QJsonArray{QStringLiteral("E999")},
              "工作流：workflow.finish 状态按引擎保守收口、原值记 claimedStatus、证据分流 cited/unknown",
              claimed + QStringLiteral(" -> ") + ok.data.value(QStringLiteral("status")).toString() +
                  QStringLiteral(" / ") + ok.summary);
    }

    // 受阻后即使模型自报 fixed_verified，最终 status 仍一律为 needs_user，原值记 claimedStatus。
    {
        AgentWorkflow blockedWf;
        blockedWf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        blockedWf.recordResult(callFor(QStringLiteral("diagnostics.crashSnapshot")),
                               okResultWithEvidence(QStringLiteral("E1")));
        blockedWf.markBlocked(QStringLiteral("缺少 loader.install 能力"));
        AgentWorkflowEngine blockedEngine(&blockedWf);
        const AgentToolResult res = blockedEngine.invoke(callFor(
            QStringLiteral("workflow.finish"),
            QJsonObject{{QStringLiteral("report"), QStringLiteral("需要手动升级加载器")},
                        {QStringLiteral("unresolved"), QStringLiteral("加载器版本过低")},
                        {QStringLiteral("rootCause"), QStringLiteral("LOADER_VERSION_TOO_OLD")},
                        {QStringLiteral("status"), QStringLiteral("fixed_verified")},
                        {QStringLiteral("evidenceIds"),
                         QJsonArray{QStringLiteral("E1"), QStringLiteral("E_FAKE")}}}));
        check(res.status == AgentToolResult::Status::Ok &&
                  res.data.value(QStringLiteral("status")).toString() == QStringLiteral("needs_user") &&
                  res.data.value(QStringLiteral("claimedStatus")).toString() ==
                      QStringLiteral("fixed_verified") &&
                  res.data.value(QStringLiteral("evidenceIds")).toArray() ==
                      QJsonArray{QStringLiteral("E1")} &&
                  res.data.value(QStringLiteral("citedEvidenceIds")).toArray() ==
                      QJsonArray{QStringLiteral("E1")} &&
                  res.data.value(QStringLiteral("unknownEvidenceIds")).toArray() ==
                      QJsonArray{QStringLiteral("E_FAKE")},
              "工作流：受阻后填 fixed_verified 仍收口为 needs_user，未知证据进 unknownEvidenceIds",
              res.summary);
    }

    {
        auto wf = makeReadyWorkflow();
        AgentWorkflowEngine wfEngine(wf.get());
        const AgentToolResult badEnum = wfEngine.invoke(callFor(
            QStringLiteral("workflow.finish"),
            QJsonObject{{QStringLiteral("report"), QStringLiteral("完成总结")},
                        {QStringLiteral("status"), QStringLiteral("partially_fixed")}}));
        check(badEnum.status == AgentToolResult::Status::Error &&
                  badEnum.error.kind == Agent::ErrorKind::ToolError &&
                  wf->stage() != AgentWorkflowStage::Report,
              "工作流：workflow.finish 非法 status 枚举被拒且不推进阶段", badEnum.summary);

        const AgentToolResult badRootType = wfEngine.invoke(callFor(
            QStringLiteral("workflow.finish"),
            QJsonObject{{QStringLiteral("report"), QStringLiteral("完成总结")},
                        {QStringLiteral("rootCause"), 123}}));
        check(badRootType.status == AgentToolResult::Status::Error &&
                  badRootType.error.kind == Agent::ErrorKind::ToolError,
              "工作流：workflow.finish rootCause 非字符串被拒", badRootType.summary);

        const AgentToolResult badStatusType = wfEngine.invoke(callFor(
            QStringLiteral("workflow.finish"),
            QJsonObject{{QStringLiteral("report"), QStringLiteral("完成总结")},
                        {QStringLiteral("status"), true}}));
        check(badStatusType.status == AgentToolResult::Status::Error &&
                  badStatusType.error.kind == Agent::ErrorKind::ToolError,
              "工作流：workflow.finish status 非字符串被拒", badStatusType.summary);

        const AgentToolResult badEvidenceType = wfEngine.invoke(callFor(
            QStringLiteral("workflow.finish"),
            QJsonObject{{QStringLiteral("report"), QStringLiteral("完成总结")},
                        {QStringLiteral("evidenceIds"), QStringLiteral("E1")}}));
        check(badEvidenceType.status == AgentToolResult::Status::Error &&
                  badEvidenceType.error.kind == Agent::ErrorKind::ToolError,
              "工作流：workflow.finish evidenceIds 非数组被拒", badEvidenceType.summary);

        const AgentToolResult badEvidenceItem = wfEngine.invoke(callFor(
            QStringLiteral("workflow.finish"),
            QJsonObject{{QStringLiteral("report"), QStringLiteral("完成总结")},
                        {QStringLiteral("evidenceIds"), QJsonArray{QStringLiteral("E1"), 42}}}));
        check(badEvidenceItem.status == AgentToolResult::Status::Error &&
                  badEvidenceItem.error.kind == Agent::ErrorKind::ToolError,
              "工作流：workflow.finish evidenceIds 元素非字符串被拒", badEvidenceItem.summary);
    }

    // ---------- 完成闸：崩溃处置两个诊断工具等价 ----------
    {
        // 崩溃处置的必调工具是「拿到现场」这件事，两个诊断工具任一个都算。
        // 只认一个（早先硬绑 `diagnostics.crash`）会让只调 `crashSnapshot` 的那条路
        // 无论修得多好，`workflow.finish` 都以「缺少必需的工具调用」失败。
        const auto finishWithDiagnostic = [](const QString &diagnosticTool) {
            auto wf = std::make_unique<AgentWorkflow>();
            wf->setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
            wf->setCrashKey(QStringLiteral("inst-1|crash.txt|2026-01-01T00:00:00Z"));
            QString problem;
            bool ok = wf->submitPlan(
                QStringLiteral("关掉冲突模组"),
                {stepFor(QStringLiteral("mods.setEnabled"),
                         QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                     {QStringLiteral("enabled"), false}}),
                 stepFor(QStringLiteral("diagnostics.startup"), {}, QStringLiteral("验证"), true)},
                &problem);
            wf->approvePlan(true);
            wf->recordResult(callFor(diagnosticTool), okResultWithEvidence(QStringLiteral("E1")));
            // 计划两步按顺序记账，完成闸看的是「计划批准 + 步数 + 验证 + 证据 + 必调工具」。
            // 记账要带**计划那一步的参数**：同名不同参不算这一步（决定 2）。
            wf->recordResult(callFor(QStringLiteral("mods.setEnabled"),
                                     QJsonObject{{QStringLiteral("fileName"),
                                                  QStringLiteral("a.jar")},
                                                 {QStringLiteral("enabled"), false}}),
                             okResultWithEvidence(QStringLiteral("E2")));
            wf->recordResult(callFor(QStringLiteral("diagnostics.startup")),
                             okResultWithEvidence(QStringLiteral("E3")));
            QString gateProblem;
            const bool canFinish = wf->canFinish(&gateProblem);
            return std::make_pair(ok && canFinish, gateProblem);
        };
        const auto snapshotPath =
            finishWithDiagnostic(QStringLiteral("diagnostics.crashSnapshot"));
        check(snapshotPath.first,
              "工作流：只调 diagnostics.crashSnapshot 也能通过完成闸（提示词走的那条路）",
              snapshotPath.second);
        const auto crashPath = finishWithDiagnostic(QStringLiteral("diagnostics.crash"));
        check(crashPath.first, "工作流：只调 diagnostics.crash 也能通过完成闸", crashPath.second);

        // 两个都没调：仍然拒绝，并且点名缺的是哪一个。
        auto wf = std::make_unique<AgentWorkflow>();
        wf->setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        wf->setCrashKey(QStringLiteral("inst-1|crash.txt|2026-01-01T00:00:00Z"));
        QString problem;
        wf->submitPlan(QStringLiteral("关掉冲突模组"), validPlanSteps(), &problem);
        wf->approvePlan(true);
        wf->recordResult(callFor(QStringLiteral("mods.setEnabled"),
                                 QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                             {QStringLiteral("enabled"), false}}),
                         okResultWithEvidence(QStringLiteral("E2")));
        wf->recordResult(callFor(QStringLiteral("diagnostics.startup")),
                         okResultWithEvidence(QStringLiteral("E3")));
        check(!wf->canFinish(&problem) && problem.contains(QStringLiteral("diagnostics.crash")),
              "工作流：两个诊断工具都没调时完成闸拒绝并点名", problem);
    }

    // ---------- 完成闸的拒绝：必碰工具、计划未执行完 ----------
    {
        const auto reportBlockedMentioned = [](const QString &problem) {
            return problem.contains(QStringLiteral("workflow.reportBlocked"));
        };
        // 计划不再强制：没提交计划时完成闸看的是崩溃处置要不要现场。
        AgentWorkflow noPlan;
        noPlan.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        noPlan.setCrashKey(QStringLiteral("inst-1|crash.txt|2026-01-01T00:00:00Z"));
        QString problem;
        check(!noPlan.canFinish(&problem) && problem.contains(QStringLiteral("diagnostics.crash")),
              "工作流：没取到现场的拒绝点名崩溃诊断", problem);

        // 计划已批准但一步都没执行。
        AgentWorkflow notExecuted;
        notExecuted.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        notExecuted.submitPlan(QStringLiteral("关掉冲突模组"), validPlanSteps(), &problem);
        notExecuted.approvePlan(true);
        check(!notExecuted.canFinish(&problem) && reportBlockedMentioned(problem) &&
                  problem.contains(QStringLiteral("未执行")),
              "工作流：计划未执行完的拒绝文案指向 workflow.reportBlocked", problem);

        // 修复步执行了、验证步还没跑：拒绝理由说的是还剩几步（验证步就是那一步）。
        AgentWorkflow notVerified;
        notVerified.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        notVerified.submitPlan(QStringLiteral("关掉冲突模组"), validPlanSteps(), &problem);
        notVerified.approvePlan(true);
        notVerified.recordResult(callFor(QStringLiteral("mods.setEnabled"),
                                        QJsonObject{{QStringLiteral("fileName"),
                                                     QStringLiteral("a.jar")},
                                                    {QStringLiteral("enabled"), false}}),
                                 okResultWithEvidence(QStringLiteral("E1")));
        check(!notVerified.canFinish(&problem) && reportBlockedMentioned(problem) &&
                  problem.contains(QStringLiteral("未执行")),
              "工作流：验证步未跑的拒绝文案指向 workflow.reportBlocked", problem);
    }

    // ---------- 端到端：只调 crashSnapshot 的完整闭环能报完成 ----------
    {
        StubEngine snapshotStub;
        snapshotStub.name = QStringLiteral("diagnostics.crashSnapshot");
        snapshotStub.last = okResultWithEvidence(QStringLiteral("E-SNAP"));
        StubEngine repairStub;
        repairStub.name = QStringLiteral("mods.setEnabled");
        repairStub.last = okResultWithEvidence(QStringLiteral("E-FIX"));
        StubEngine verifyStub;
        verifyStub.name = QStringLiteral("diagnostics.startup");
        verifyStub.last = okResultWithEvidence(QStringLiteral("E-VERIFY"));

        AgentWorkflow wf;
        wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentWorkflowEngine wfEngine(&wf);
        AgentCompositeToolEngine composite;
        composite.addEngine(&snapshotStub);
        composite.addEngine(&repairStub);
        composite.addEngine(&verifyStub);
        composite.addEngine(&wfEngine);
        composite.setWorkflow(&wf);

        // 现场：只碰 diagnostics.crashSnapshot（提示词让模型走的那条路）。
        const AgentToolResult snap =
            composite.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(snap.ok(), "工作流闭环：崩溃快照拿到现场", snap.summary);

        QString problem;
        check(wf.submitPlan(QStringLiteral("关掉冲突模组"), validPlanSteps(), &problem),
              "工作流闭环：计划可提交", problem);
        wf.approvePlan(true);
        check(composite.invoke(callFor(
                  QStringLiteral("mods.setEnabled"),
                  QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                              {QStringLiteral("enabled"), false}})).ok(),
              "工作流闭环：修复步执行成功");
        check(composite.invoke(callFor(QStringLiteral("diagnostics.startup"))).ok(),
              "工作流闭环：验证步执行成功");

        const AgentToolResult finished = wfEngine.invoke(callFor(
            QStringLiteral("workflow.finish"),
            QJsonObject{{QStringLiteral("report"), QStringLiteral("停用了重复模组，验证通过")},
                        {QStringLiteral("rootCause"), QStringLiteral("DUPLICATE_MOD")},
                        {QStringLiteral("status"), QStringLiteral("fixed_verified")},
                        {QStringLiteral("evidenceIds"),
                         QJsonArray{QStringLiteral("E-SNAP"), QStringLiteral("E-FIX")}}}));
        check(finished.status == AgentToolResult::Status::Ok &&
                  finished.data.value(QStringLiteral("status")).toString() ==
                      QStringLiteral("fixed"),
              "工作流闭环：只调 crashSnapshot 的完整闭环里 workflow.finish 成功",
              finished.summary);
    }

    // ---------- 端到端：workflow.reportBlocked 之后能报完成 ----------
    {
        StubEngine snapshotStub;
        snapshotStub.name = QStringLiteral("diagnostics.crashSnapshot");
        snapshotStub.last = okResultWithEvidence(QStringLiteral("E-SNAP"));
        AgentWorkflow wf;
        wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentWorkflowEngine wfEngine(&wf);
        AgentCompositeToolEngine composite;
        composite.addEngine(&snapshotStub);
        composite.addEngine(&wfEngine);
        composite.setWorkflow(&wf);

        composite.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        // 受阻是独立的终止路：阶段转 Blocked 之后完成闸不再要求计划与验证。
        wf.markBlocked(QStringLiteral("缺少 loader.install 能力"));
        const AgentToolResult finished = wfEngine.invoke(callFor(
            QStringLiteral("workflow.finish"),
            QJsonObject{{QStringLiteral("report"), QStringLiteral("需要手动升级加载器")},
                        {QStringLiteral("unresolved"), QStringLiteral("加载器版本过低")},
                        {QStringLiteral("rootCause"), QStringLiteral("LOADER_VERSION_TOO_OLD")},
                        {QStringLiteral("status"), QStringLiteral("needs_user")}}));
        check(finished.status == AgentToolResult::Status::Ok &&
                  finished.data.value(QStringLiteral("status")).toString() ==
                      QStringLiteral("needs_user"),
              "工作流闭环：受阻之后 workflow.finish 成功且结论是 needs_user", finished.summary);
    }

    // ---------- 漏写 verify 的执行型验证步自动认 ----------
    {
        AgentWorkflow wf;
        wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QString problem;
        check(wf.submitPlan(
                  QStringLiteral("事务验证"),
                  {stepFor(QStringLiteral("mods.setEnabled"),
                           QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                       {QStringLiteral("enabled"), false}}),
                   stepFor(QStringLiteral("repair.verify"),
                           QJsonObject{{QStringLiteral("transactionId"), QStringLiteral("tx-1")}})},
                  &problem),
              "工作流：repair.verify 漏写 verify 也被认成验证步", problem);
        const QList<AgentPlanStep> planned = wf.planSteps();
        check(planned.size() == 2 && planned.at(1).verify,
              "工作流：自动认出的验证步回写进计划（计划卡上看得到）");
    }

    // ---------- 只读会话禁止写 ----------
    AgentWorkflow third;
    AgentSkill readOnlyVariant = AgentSkillRegistry::find(QStringLiteral("general"));
    readOnlyVariant.readOnly = true;  // 生产里没有只读技能了，这里直接构造覆盖这条分支
    third.setSkill(readOnlyVariant);
    StubEngine writeStub;
    writeStub.name = QStringLiteral("settings.set");
    writeStub.last = okResultWithEvidence(QStringLiteral("E4"));
    AgentCompositeToolEngine thirdComposite;
    thirdComposite.addEngine(&writeStub);
    thirdComposite.setWorkflow(&third);
    const AgentToolResult readOnlyBlocked = thirdComposite.invoke(
        callFor(QStringLiteral("settings.set"),
                QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                            {QStringLiteral("value"), QStringLiteral("2048")}}));
    check(readOnlyBlocked.status == AgentToolResult::Status::Error,
          "工作流：只读模式拒绝写工具");
    check(writeStub.calls == 0, "工作流：只读模式下写工具没执行");

    // ---------- 提交计划不再按会话拦：主入口里能走计划卡 ----------
    {
        AgentWorkflow mainWorkflow;
        mainWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentWorkflowEngine mainEngine(&mainWorkflow);
        const AgentToolResult planned = mainEngine.invoke(
            callFor(QStringLiteral("workflow.submitPlan"),
                    QJsonObject{
                        {QStringLiteral("goal"), QStringLiteral("停掉冲突模组")},
                        {QStringLiteral("steps"),
                         QJsonArray{
                             QJsonObject{
                                 {QStringLiteral("tool"), QStringLiteral("mods.setEnabled")},
                                 {QStringLiteral("arguments"),
                                  QJsonObject{{QStringLiteral("fileName"),
                                               QStringLiteral("a.jar")},
                                              {QStringLiteral("enabled"), false}}},
                                 {QStringLiteral("reason"), QStringLiteral("先停掉它")}},
                             QJsonObject{
                                 {QStringLiteral("tool"), QStringLiteral("diagnostics.startup")},
                                 {QStringLiteral("reason"), QStringLiteral("看诊断")},
                                 {QStringLiteral("verify"), true}}}}}));
        check(planned.status == AgentToolResult::Status::ApprovalRequired,
              "工作流：主入口提交计划走计划卡审批", planned.summary);
        check(mainWorkflow.stage() == AgentWorkflowStage::AwaitPlanApproval &&
                  mainWorkflow.planSteps().size() == 2,
              "工作流：主入口的计划进到等审批阶段");
    }

    // ---------- Auto-safe 丢弃审批：只清待审批项，不作废计划 ----------
    {
        QJsonObject planArguments{
            {QStringLiteral("goal"), QStringLiteral("关掉冲突模组")},
            {QStringLiteral("steps"),
             QJsonArray{QJsonObject{
                            {QStringLiteral("tool"), QStringLiteral("mods.setEnabled")},
                            {QStringLiteral("arguments"),
                             QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                         {QStringLiteral("enabled"), false}}},
                            {QStringLiteral("reason"), QStringLiteral("先停掉它")}},
                        QJsonObject{{QStringLiteral("tool"), QStringLiteral("diagnostics.startup")},
                                    {QStringLiteral("reason"), QStringLiteral("看诊断")},
                                    {QStringLiteral("verify"), true}}}}};
        AgentWorkflow discardWorkflow;
        discardWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentWorkflowEngine discardEngine(&discardWorkflow);
        const AgentToolResult firstPlan = discardEngine.invoke(
            callFor(QStringLiteral("workflow.submitPlan"), planArguments));
        const QString firstId = firstPlan.approval.value(QStringLiteral("approvalId")).toString();
        check(firstPlan.status == AgentToolResult::Status::ApprovalRequired && !firstId.isEmpty(),
              "工作流：待审批计划卡带 id");
        check(discardEngine.resolveApproval(firstId, true).status ==
                  AgentToolResult::Status::Ok && discardWorkflow.planApproved(),
              "工作流：夹具计划已批准");

        QJsonObject otherPlan = planArguments;
        QJsonArray otherSteps = otherPlan.value(QStringLiteral("steps")).toArray();
        QJsonObject otherStep = otherSteps.at(0).toObject();
        otherStep.insert(QStringLiteral("arguments"),
                         QJsonObject{{QStringLiteral("fileName"), QStringLiteral("b.jar")},
                                     {QStringLiteral("enabled"), false}});
        otherSteps.replace(0, otherStep);
        otherPlan.insert(QStringLiteral("steps"), otherSteps);
        const AgentToolResult secondPlan = discardEngine.invoke(
            callFor(QStringLiteral("workflow.submitPlan"), otherPlan));
        const QString secondId = secondPlan.approval.value(QStringLiteral("approvalId")).toString();
        check(secondPlan.status == AgentToolResult::Status::ApprovalRequired &&
                  !secondId.isEmpty(),
              "工作流：第二份计划卡带 id", secondPlan.summary);

        discardEngine.discardApproval(secondId);
        check(discardWorkflow.stage() == AgentWorkflowStage::AwaitPlanApproval &&
                  discardWorkflow.planSteps().size() == 2,
              "工作流：丢弃审批只清卡片，不作废计划");
        check(discardEngine.resolveApproval(secondId, true).status ==
                  AgentToolResult::Status::Error,
              "工作流：丢弃后的审批 id 失效");
    }

    // ---------- 复合闸的错误码：拦下来的原因决定码 ----------
    //
    // 同一个 `gate()` 拦下有三类原因，给模型的下一步完全不同：会话不支持要换路，
    // 计划没批 / 工作流已失败要先去补那一步。全落回 `unknown` 时模型只能盲猜。
    {
        const auto codeOf = [](const AgentToolResult &result) {
            return result.data.value(QStringLiteral("errorCode")).toString();
        };

        // ① 白名单外没有这条路：只剩一种会话后白名单是全部内置工具，所以这里的「白名单外」
        //    只剩只读变体那一种（见 ③）。原来用 `play.*` 构造，现在 `play.*` 也在白名单里了。

        // ② 计划外的写：缺的是「先提交计划等批准」这一步 —— 现在按逐次确认交出审批卡，
        //    不再在闸上拒绝（决定 2）。
        {
            AgentWorkflow wf;
            wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
            StubEngine mods;
            mods.name = QStringLiteral("mods.setEnabled");
            mods.last = okResultWithEvidence(QStringLiteral("E1"));
            mods.approval = true;
            AgentCompositeToolEngine composite;
            composite.addEngine(&mods);
            composite.setWorkflow(&wf);
            const AgentToolResult out =
                composite.invoke(callFor(QStringLiteral("mods.setEnabled"),
                                         QJsonObject{{QStringLiteral("fileName"),
                                                      QStringLiteral("a.jar")},
                                                     {QStringLiteral("enabled"), false}}));
            check(out.status == AgentToolResult::Status::ApprovalRequired && mods.resolved == 0,
                  "闸错误码：计划没批时写工具逐次确认、没有被自动批准", out.summary);
            composite.cancelPending();
        }

        // ③ 只读会话里的写：会话不支持，不是缺上下文。
        {
            AgentWorkflow wf;
            AgentSkill readOnlyVariant = AgentSkillRegistry::find(QStringLiteral("general"));
            readOnlyVariant.readOnly = true;  // 生产里没有只读技能，这里直接构造
            wf.setSkill(readOnlyVariant);
            StubEngine settings;
            settings.name = QStringLiteral("settings.set");
            settings.last = okResultWithEvidence(QStringLiteral("E1"));
            AgentCompositeToolEngine composite;
            composite.addEngine(&settings);
            composite.setWorkflow(&wf);
            const AgentToolResult out =
                composite.invoke(callFor(QStringLiteral("settings.set"),
                                         QJsonObject{{QStringLiteral("key"),
                                                      QStringLiteral("memory.xmx")},
                                                     {QStringLiteral("value"),
                                                      QStringLiteral("4096")}}));
            check(out.status == AgentToolResult::Status::Error && settings.calls == 0,
                  "闸错误码：只读模式的写工具被拒且没有执行", out.summary);
            check(codeOf(out) == QStringLiteral("unsupported_operation"),
                  "闸错误码：只读模式的写 → unsupported_operation",
                  codeOf(out));
        }

        // ④ 复合层找不到引擎：这个工具名本会话没有实现。
        {
            AgentCompositeToolEngine composite;
            const AgentToolResult out = composite.invoke(callFor(QStringLiteral("no.such.tool")));
            check(out.status == AgentToolResult::Status::Error &&
                      codeOf(out) == QStringLiteral("unsupported_operation"),
                  "闸错误码：找不到引擎 → unsupported_operation", codeOf(out));
        }

        // ⑤ 审批卡已失效：再交同一张卡是状态冲突。
        {
            AgentCompositeToolEngine composite;
            const AgentToolResult out =
                composite.resolveApproval(QStringLiteral("expired-approval"), true);
            check(out.status == AgentToolResult::Status::Error &&
                      codeOf(out) == QStringLiteral("transaction_conflict"),
                  "闸错误码：审批已失效 → transaction_conflict", codeOf(out));
        }

        // ⑥ 工作流引擎自己的失败：参数问题一律 invalid_arguments，失效的计划卡是状态冲突。
        {
            AgentWorkflow wf;
            wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
            AgentWorkflowEngine engine(&wf);
            const AgentToolResult noGoal = engine.invoke(callFor(
                QStringLiteral("workflow.submitPlan"),
                QJsonObject{{QStringLiteral("goal"), QString()},
                            {QStringLiteral("steps"),
                             QJsonArray{QJsonObject{
                                 {QStringLiteral("tool"), QStringLiteral("diagnostics.startup")},
                                 {QStringLiteral("reason"), QStringLiteral("看看")},
                                 {QStringLiteral("verify"), true}}}}}));
            check(noGoal.status == AgentToolResult::Status::Error &&
                      codeOf(noGoal) == QStringLiteral("invalid_arguments"),
                  "工作流错误码：缺少目标的计划 → invalid_arguments", codeOf(noGoal));

            const AgentToolResult emptyReport = engine.invoke(callFor(
                QStringLiteral("workflow.finish"),
                QJsonObject{{QStringLiteral("report"), QStringLiteral("   ")}}));
            check(emptyReport.status == AgentToolResult::Status::Error &&
                      codeOf(emptyReport) == QStringLiteral("invalid_arguments"),
                  "工作流错误码：空报告 → invalid_arguments", codeOf(emptyReport));

            const AgentToolResult expired =
                engine.resolveApproval(QStringLiteral("expired-plan"), true);
            check(expired.status == AgentToolResult::Status::Error &&
                      codeOf(expired) == QStringLiteral("transaction_conflict"),
                  "工作流错误码：失效的计划卡 → transaction_conflict", codeOf(expired));

            AgentWorkflowEngine unattached(nullptr);
            const AgentToolResult noWorkflow =
                unattached.invoke(callFor(QStringLiteral("workflow.finish")));
            check(noWorkflow.status == AgentToolResult::Status::Error &&
                      codeOf(noWorkflow) == QStringLiteral("unsupported_operation"),
                  "工作流错误码：引擎没接工作流 → unsupported_operation", codeOf(noWorkflow));
        }

    {
        AgentWorkflow wf;
        wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        const QJsonObject beginArgs{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
        const QJsonObject verifyArgs{{QStringLiteral("transactionId"), QStringLiteral("tx-probe")}};
        AgentPlanStep verify = stepFor(QStringLiteral("repair.verify"), verifyArgs);
        QString problem;
        check(wf.submitPlan(QStringLiteral("Resume verification"),
                            {stepFor(QStringLiteral("repair.begin"), beginArgs), verify}, &problem),
              "#304 引用回归：修复计划可提交", problem);
        wf.approvePlan(true);
        wf.recordResult(callFor(QStringLiteral("repair.begin"), beginArgs),
                        okResultWithEvidence(QStringLiteral("E1")));
        AgentToolResult failed;
        failed.status = AgentToolResult::Status::Error;
        wf.recordResult(callFor(QStringLiteral("repair.verify"), verifyArgs), failed);
        verify.arguments.insert(QStringLiteral("transactionId"),
                                QJsonObject{{QStringLiteral("$from"),
                                             QStringLiteral("step:0.result.data.transactionId")}});
        check(wf.stage() == AgentWorkflowStage::Failed && wf.amendPlan({verify}, &problem) &&
                  wf.nextStepIndex() == 1 &&
                  !wf.planSteps().constLast().deferredArguments.isEmpty(),
              "#304 续做验证可引用已完成的事务创建步骤", problem);
    }

    // ---------------------------------------------------------------- #304：workflow.amendPlan
    {
        AgentWorkflow wf;
        wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        wf.setInstanceId(QStringLiteral("inst-304"));
        AgentWorkflowEngine engine(&wf);
        const auto stepJson = [](const QString &tool, const QJsonObject &arguments,
                                 bool verify) {
            return QJsonObject{{QStringLiteral("tool"), tool},
                               {QStringLiteral("arguments"), arguments},
                               {QStringLiteral("reason"), QStringLiteral("原因")},
                               {QStringLiteral("verify"), verify}};
        };
        const QJsonObject writeArgs{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                    {QStringLiteral("enabled"), false}};
        const QJsonArray plan{QJsonObject{
            {QStringLiteral("tool"), QStringLiteral("mods.setEnabled")},
            {QStringLiteral("arguments"), writeArgs},
            {QStringLiteral("reason"), QStringLiteral("禁用冲突模组")}},
                              stepJson(QStringLiteral("mods.setEnabled"), writeArgs, false),
                              stepJson(QStringLiteral("diagnostics.startup"), {}, true)};
        const AgentToolResult submitted =
            engine.invoke(callFor(QStringLiteral("workflow.submitPlan"),
                                  QJsonObject{{QStringLiteral("goal"), QStringLiteral("修一下")},
                                              {QStringLiteral("steps"), plan}}));
        check(submitted.status == AgentToolResult::Status::ApprovalRequired,
              "#304 改计划前提：计划照常出卡", submitted.summary);
        engine.resolveApproval(
            submitted.approval.value(QStringLiteral("approvalId")).toString(), true);
        wf.recordResult(callFor(QStringLiteral("mods.setEnabled"), writeArgs),
                        okResultWithEvidence(QStringLiteral("E1")));
        check(wf.nextStepIndex() == 1, "#304 改计划前提：第一步已执行",
              QString::number(wf.nextStepIndex()));

        // 第二步失败：工作流停在 Failed，闸门说清是哪一步、现在能做什么。
        AgentWorkflowEngine::isWorkflowTool(QStringLiteral("workflow.amendPlan"));
        check(AgentWorkflowEngine::isWorkflowTool(QStringLiteral("workflow.amendPlan")),
              "#304 改计划：引擎认这个工具");
        AgentSkill crashSkill = AgentSkillRegistry::find(QStringLiteral("general"));
        check(crashSkill.allows(QStringLiteral("workflow.amendPlan")),
              "#304 改计划：白名单放行它");
        check(AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("workflow.amendPlan")) ==
                  false,
              "#304 改计划：不给会话放行（每次一张卡）");

        const AgentToolResult amended = engine.invoke(callFor(
            QStringLiteral("workflow.amendPlan"),
            QJsonObject{{QStringLiteral("planSteps"),
                         QJsonArray{stepJson(QStringLiteral("mods.setEnabled"),
                                             QJsonObject{{QStringLiteral("fileName"),
                                                          QStringLiteral("b.jar")},
                                                         {QStringLiteral("enabled"), false}},
                                             false),
                                    stepJson(QStringLiteral("diagnostics.startup"), {}, true)}},
                        {QStringLiteral("reason"), QStringLiteral("换成禁用 b")}}));
        check(amended.status == AgentToolResult::Status::ApprovalRequired &&
                  amended.data.value(QStringLiteral("amended")).toBool() &&
                  amended.data.value(QStringLiteral("startIndex")).toInt() == 1 &&
                  amended.data.value(QStringLiteral("executedSteps")).toInt() == 1 &&
                  amended.data.value(QStringLiteral("remainingSteps")).toInt() == 2,
              "#304 改计划：出一张新计划卡，只含剩下的步骤",
              amended.summary);
        const QJsonObject planJson = amended.approval.value(QStringLiteral("plan")).toObject();
        check(planJson.value(QStringLiteral("approved")).toBool() == false &&
                  planJson.value(QStringLiteral("steps")).toArray().size() == 3,
              "#304 改计划：卡上的计划是“已执行 + 新的剩余”，且未批准",
              QString::number(planJson.value(QStringLiteral("steps")).toArray().size()));

        const AgentToolResult approvedAfterAmend =
            engine.resolveApproval(amended.approval.value(QStringLiteral("approvalId")).toString(),
                                   true);
        check(approvedAfterAmend.status == AgentToolResult::Status::Ok &&
                  wf.planApproved() && wf.nextStepIndex() == 1,
              "#304 改计划：批准之后步号从停下的地方继续",
              approvedAfterAmend.summary);

        // 没有再可改的余地时明确告知（计划已收尾）。
        wf.markFinished();
        check(!wf.canAmendPlan(), "#304 改计划：已收尾的计划不能再改");
        const AgentToolResult refused = engine.invoke(callFor(
            QStringLiteral("workflow.amendPlan"),
            QJsonObject{{QStringLiteral("planSteps"), QJsonArray{}}}));
        check(refused.status == AgentToolResult::Status::Error &&
                  codeOf(refused) == QStringLiteral("missing_required_context") &&
                  refused.data.value(QStringLiteral("canAmendPlan")).toBool() == false,
              "#304 改计划：不能改时回 missing_required_context（补上就能再来）",
              refused.summary);
    }
    }

    // ---------- 挂起、中止与原地重试 ----------
    {
        AgentWorkflow wf;
        wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        const QJsonObject beginArgs{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
        QString planProblem;
        check(wf.submitPlan(QStringLiteral("挂起与重试"),
                            {stepFor(QStringLiteral("repair.begin"), beginArgs),
                             stepFor(QStringLiteral("diagnostics.startup"), {}, QStringLiteral("验证"), true)},
                            &planProblem),
              "原地重试夹具：计划可提交", planProblem);
        wf.approvePlan(true);

        AgentToolResult pending;
        pending.status = AgentToolResult::Status::Pending;
        pending.summary = QStringLiteral("正在复制工作区");
        wf.recordResult(callFor(QStringLiteral("repair.begin"), beginArgs), pending);
        check(wf.nextStepIndex() == 0 && wf.stage() == AgentWorkflowStage::Execute,
              "挂起：Pending 不动步号与阶段");

        AgentToolResult cancelled;
        cancelled.status = AgentToolResult::Status::Cancelled;
        cancelled.summary = QStringLiteral("用户拒绝了本次操作");
        wf.recordResult(callFor(QStringLiteral("repair.begin"), beginArgs), cancelled);
        check(wf.nextStepIndex() == 0 && wf.stage() == AgentWorkflowStage::Execute &&
                  wf.haltedSteps() == 1 && !wf.haltedReason().isEmpty() &&
                  wf.statusJson().value(QStringLiteral("haltedSteps")).toInt() == 1,
              "中止：拒绝/阻断记成 halted，不推进步号也不把计划判死");

        AgentToolResult conflict;
        conflict.status = AgentToolResult::Status::Error;
        conflict.summary = QStringLiteral("该实例已有活动事务");
        conflict.data =
            QJsonObject{{QStringLiteral("errorCode"), QStringLiteral("transaction_conflict")}};
        wf.recordResult(callFor(QStringLiteral("repair.begin"), beginArgs), conflict);
        check(wf.nextStepIndex() == 0 && wf.stage() == AgentWorkflowStage::Execute &&
                  wf.planCovers(QStringLiteral("repair.begin"), beginArgs),
              "原地重试：事务冲突不把计划判死，计划批准仍然覆盖这一步");
        wf.recordResult(callFor(QStringLiteral("repair.begin"), beginArgs), conflict);
        check(wf.stage() == AgentWorkflowStage::Execute, "原地重试：第二次仍可原样重发");
        wf.recordResult(callFor(QStringLiteral("repair.begin"), beginArgs), conflict);
        check(wf.stage() == AgentWorkflowStage::Failed &&
                  wf.failureReason().contains(QStringLiteral("原地重试")),
              "原地重试：第三次失败才把计划判死", wf.failureReason());
    }

    // ---------- 每步的回退方式（rollback） ----------
    {
        AgentWorkflow wf;
        wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentWorkflowEngine engine(&wf);
        const QJsonObject writeArgs{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                    {QStringLiteral("enabled"), false}};
        const AgentToolResult card = engine.invoke(callFor(
            QStringLiteral("workflow.submitPlan"),
            QJsonObject{
                {QStringLiteral("goal"), QStringLiteral("带回退的计划")},
                {QStringLiteral("steps"),
                 QJsonArray{
                     QJsonObject{{QStringLiteral("tool"), QStringLiteral("mods.setEnabled")},
                                 {QStringLiteral("arguments"), writeArgs},
                                 {QStringLiteral("reason"), QStringLiteral("禁用冲突模组")},
                                 {QStringLiteral("rollback"),
                                  QStringLiteral("repair.finish rollback")}},
                     QJsonObject{{QStringLiteral("tool"), QStringLiteral("diagnostics.startup")},
                                 {QStringLiteral("arguments"), QJsonObject{}},
                                 {QStringLiteral("reason"), QStringLiteral("验证")},
                                 {QStringLiteral("verify"), true}}}}}));
        const QJsonArray steps = card.approval.value(QStringLiteral("plan"))
                                     .toObject()
                                     .value(QStringLiteral("steps"))
                                     .toArray();
        check(card.status == AgentToolResult::Status::ApprovalRequired && steps.size() == 2 &&
                  steps.at(0).toObject().value(QStringLiteral("rollback")).toString() ==
                      QStringLiteral("repair.finish rollback"),
              "回退方式：schema 收、解析时留着，计划卡上带 rollback", card.summary);
        check(wf.planPreview().contains(QStringLiteral("repair.finish rollback")),
              "回退方式：计划预览里显示每步的回退", wf.planPreview());
    }

    // ---------- P0：线上名对齐 m_touchedTools/步骤推进 + 默认参数等价匹配 ----------
    {
        AgentWorkflow wf;
        wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        wf.setCrashKey(QStringLiteral("crash-p0"));
        QString p;
        const QJsonObject fixArgs{{QStringLiteral("projectId"), QStringLiteral("sodium")},
                                  {QStringLiteral("workspaceId"), QStringLiteral("ws-p0")}};
        const QJsonObject verifyArgs{{QStringLiteral("transactionId"), QStringLiteral("tx-p0")}};
        check(wf.submitPlan(
                  QStringLiteral("P0 对齐测试"),
                  {stepFor(QStringLiteral("mods.installFix"), fixArgs),
                   stepFor(QStringLiteral("repair.verify"), verifyArgs, QStringLiteral("验证"), true)},
                  &p),
              "P0：提交对齐测试计划", p);
        wf.approvePlan(true);

        // 线上下划线名调用 diagnostics_crashSnapshot 应计入 m_touchedTools（满足崩溃现场闸）。
        wf.recordResult(callFor(QStringLiteral("diagnostics_crashSnapshot")),
                        okResultWithEvidence(QStringLiteral("E1")));

        // 显式多传等价默认值（source=modrinth, installDependencies=true）仍命中 planCovers 并推进步数。
        QJsonObject fixWithDefaults = fixArgs;
        fixWithDefaults.insert(QStringLiteral("source"), QStringLiteral("modrinth"));
        fixWithDefaults.insert(QStringLiteral("installDependencies"), true);
        check(wf.planCovers(QStringLiteral("mods.installFix"), fixWithDefaults),
              "P0：多传等价默认值仍命中 planCovers");
        QJsonObject fixNonDefault = fixArgs;
        fixNonDefault.insert(QStringLiteral("source"), QStringLiteral("curseforge"));
        check(!wf.planCovers(QStringLiteral("mods.installFix"), fixNonDefault),
              "P0：非默认值不命中 planCovers");
        wf.recordResult(callFor(QStringLiteral("mods_installFix"), fixWithDefaults),
                        okResultWithEvidence(QStringLiteral("E2")));
        check(wf.nextStepIndex() == 1,
              "P0：线上名 + 等价默认值成功推进计划第 1 步",
              QString::number(wf.nextStepIndex()));

        // 验证步也传等价默认值（milestone=main_menu）且用线上名调用，完成后可通过 canFinish。
        QJsonObject verifyWithDefault = verifyArgs;
        verifyWithDefault.insert(QStringLiteral("milestone"), QStringLiteral("main_menu"));
        wf.recordResult(callFor(QStringLiteral("repair_verify"), verifyWithDefault),
                        okResultWithEvidence(QStringLiteral("E3")));
        QString finishProblem;
        check(wf.nextStepIndex() == 2 && wf.canFinish(&finishProblem),
              "P0：线上名记录的崩溃快照与验证步可通过完成闸", finishProblem);
    }

    // ---------- P1：workflow.amendPlan 接受 steps 别名 ----------
    {
        AgentWorkflow wf;
        wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        wf.setInstanceId(QStringLiteral("inst-p1-alias"));
        AgentWorkflowEngine engine(&wf);
        const QJsonObject writeArgs{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                    {QStringLiteral("enabled"), false}};
        const QJsonObject verifyStep{{QStringLiteral("tool"), QStringLiteral("diagnostics.startup")},
                                     {QStringLiteral("arguments"), QJsonObject{}},
                                     {QStringLiteral("reason"), QStringLiteral("验证")},
                                     {QStringLiteral("verify"), true}};
        const QJsonArray initialSteps{
            QJsonObject{{QStringLiteral("tool"), QStringLiteral("mods.setEnabled")},
                        {QStringLiteral("arguments"), writeArgs},
                        {QStringLiteral("reason"), QStringLiteral("禁用 a")}},
            verifyStep};
        const AgentToolResult submitted = engine.invoke(
            callFor(QStringLiteral("workflow.submitPlan"),
                    QJsonObject{{QStringLiteral("goal"), QStringLiteral("别名测试")},
                                {QStringLiteral("steps"), initialSteps}}));
        engine.resolveApproval(submitted.approval.value(QStringLiteral("approvalId")).toString(), true);
        const AgentToolResult amended = engine.invoke(
            callFor(QStringLiteral("workflow.amendPlan"),
                    QJsonObject{{QStringLiteral("steps"),
                                 QJsonArray{QJsonObject{
                                                {QStringLiteral("tool"), QStringLiteral("mods.setEnabled")},
                                                {QStringLiteral("arguments"),
                                                 QJsonObject{{QStringLiteral("fileName"), QStringLiteral("b.jar")},
                                                             {QStringLiteral("enabled"), false}}},
                                                {QStringLiteral("reason"), QStringLiteral("改为禁用 b")}},
                                            verifyStep}},
                                {QStringLiteral("reason"), QStringLiteral("使用 steps 别名")}}));
        check(amended.status == AgentToolResult::Status::ApprovalRequired &&
                  amended.data.value(QStringLiteral("amended")).toBool() &&
                  amended.data.value(QStringLiteral("remainingSteps")).toInt() == 2,
              "P1：workflow.amendPlan 直接接受 steps 别名", amended.summary);
    }

    // ---------- P2：含 $from 引用的已批准计划重复提交可命中复用 ----------
    {
        AgentWorkflow wf;
        wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        wf.setInstanceId(QStringLiteral("inst-p2-reuse"));
        AgentWorkflowEngine engine(&wf);
        const QJsonArray stepsWithFrom{
            QJsonObject{{QStringLiteral("tool"), QStringLiteral("repair.begin")},
                        {QStringLiteral("arguments"),
                         QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}}},
                        {QStringLiteral("reason"), QStringLiteral("开启事务")}},
            QJsonObject{{QStringLiteral("tool"), QStringLiteral("fs.write")},
                        {QStringLiteral("arguments"),
                         QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                                     {QStringLiteral("content"), QStringLiteral("x=1")},
                                     {QStringLiteral("workspaceId"),
                                      QJsonObject{{QStringLiteral("$from"),
                                                   QStringLiteral("step:0.result.data.workspaceId")}}}}},
                        {QStringLiteral("reason"), QStringLiteral("修改配置")}},
            QJsonObject{{QStringLiteral("tool"), QStringLiteral("diagnostics.startup")},
                        {QStringLiteral("arguments"), QJsonObject{}},
                        {QStringLiteral("reason"), QStringLiteral("验证")},
                        {QStringLiteral("verify"), true}}};
        const QJsonObject submitArgs{{QStringLiteral("goal"), QStringLiteral("P2 $from 复用测试")},
                                     {QStringLiteral("steps"), stepsWithFrom}};
        const AgentToolResult firstCard =
            engine.invoke(callFor(QStringLiteral("workflow.submitPlan"), submitArgs));
        check(firstCard.status == AgentToolResult::Status::ApprovalRequired,
              "P2：含 $from 计划首次提交出审批卡", firstCard.summary);
        engine.resolveApproval(firstCard.approval.value(QStringLiteral("approvalId")).toString(),
                               true);
        const AgentToolResult reused =
            engine.invoke(callFor(QStringLiteral("workflow.submitPlan"), submitArgs));
        check(reused.status == AgentToolResult::Status::Ok &&
                  reused.data.value(QStringLiteral("reusedRepeat")).toBool(),
              "P2：含 $from 的已批准计划重复提交直接复用不重复出卡", reused.summary);
    }
}
