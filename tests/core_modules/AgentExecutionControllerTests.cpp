/**
 * @file AgentExecutionControllerTests.cpp
 * @brief 执行控制器：状态机、参数校验、预算、去重、硬错误封口、写操作工作区闸、阻塞上报。
 *
 * 这些规则以前散在提示词里靠模型自觉，现在都写成了代码 —— 用例逐条钉行为。
 */

#include "Support.hpp"

#include "AgentLauncherTestHost.hpp"

#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentCrashSnapshot.hpp"
#include "agent/AgentExecutionController.hpp"
#include "agent/AgentLauncherTools.hpp"
#include "agent/AgentRepairState.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentTool.hpp"
#include "agent/AgentToolDetailText.hpp"
#include "agent/AgentToolError.hpp"
#include "agent/AgentWorkflow.hpp"
#include "agent/AgentWorkflowEngine.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPair>
#include <QString>
#include <QTemporaryDir>
#include <QUuid>

namespace {

Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-exec");
    call.name = name;
    call.arguments = arguments;
    return call;
}

/// 一个假引擎：每次都回 Ok，并带一条证据；用来观察控制器放不放行。
class FakeInnerEngine final : public AgentToolEngine {
public:
    QStringList tools{QStringLiteral("diagnostics.crashSnapshot"),
                      QStringLiteral("instance.context"),
                      QStringLiteral("logs.search"),
                      QStringLiteral("mods.analyzeCompatibility"),
                      QStringLiteral("fs.write"),
                      QStringLiteral("mods.setEnabled"),
                      QStringLiteral("repair.begin"),
                      QStringLiteral("repair.verify"),
                      QStringLiteral("repair.finish"),
                      QStringLiteral("instance.testLaunch"),
                      QStringLiteral("mods.bisect"),
                      QStringLiteral("workflow.submitPlan"),
                      QStringLiteral("workflow.finish"),
                      QStringLiteral("workflow.startNewIncident"),
                      QStringLiteral("mods.listVersions"),
                      QStringLiteral("loader.inspect"),
                      QStringLiteral("resources.install"),
                      QStringLiteral("mods.installFix"),
                      QStringLiteral("mods.resolveProject")};

    QJsonArray schemas() const override {
        QJsonArray result;
        for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
            if (!tools.contains(spec.name)) continue;
            result.append(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("function")},
                {QStringLiteral("function"),
                 QJsonObject{{QStringLiteral("name"), AgentToolRegistry::wireName(spec.name)},
                             {QStringLiteral("description"), spec.description},
                             {QStringLiteral("parameters"), spec.schema}}}});
        }
        return result;
    }
    bool handles(const QString &internalName) const override {
        return tools.contains(internalName);
    }
    AgentToolResult invoke(const Agent::ToolCall &call) override {
        ++invokes;
        lastCall = call;
        const QString internal = AgentToolRegistry::internalName(call.name);
        // 需要审批的工具：先只回审批卡，等 resolveApproval 再给结果。
        if (approvalTools.contains(internal)) {
            AgentToolResult asked;
            asked.status = AgentToolResult::Status::ApprovalRequired;
            asked.summary = QStringLiteral("需要审批");
            asked.approval = QJsonObject{{QStringLiteral("approvalId"),
                                          QStringLiteral("approval-1")}};
            return asked;
        }
        if (hardFailure) {
            AgentToolResult failed;
            failed.status = AgentToolResult::Status::Error;
            failed.summary = QStringLiteral("硬错误");
            failed.error.kind = Agent::ErrorKind::ToolError;
            failed.error.message = failed.summary;
            failed.error.retryable = false;
            return failed;
        }
        if (!failureCode.isEmpty()) {
            // 带标准码的失败：用来钉封口判据（同一个码在控制器那一层怎么判）。
            AgentToolResult failed;
            failed.status = AgentToolResult::Status::Error;
            failed.summary = QStringLiteral("模拟失败");
            failed.error.kind = Agent::ErrorKind::ToolError;
            failed.error.message = failed.summary;
            failed.data = QJsonObject{{QStringLiteral("errorCode"), failureCode}};
            return failed;
        }
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QStringLiteral("ok");
        result.data = QJsonObject{
            {QStringLiteral("evidence"),
             QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("E%1").arg(invokes)},
                                    {QStringLiteral("kind"), QStringLiteral("tool")},
                                    {QStringLiteral("source"),
                                     AgentToolRegistry::internalName(call.name)}}}}};
        for (auto it = extraData.begin(); it != extraData.end(); ++it) {
            result.data.insert(it.key(), it.value());
        }
        if (!milestone.isEmpty()) result.data.insert(QStringLiteral("milestone"), milestone);
        if (internal == QStringLiteral("workflow.finish")) {
            result.data.insert(QStringLiteral("status"), QStringLiteral("fixed"));
        }
        // 崩溃快照那一路还要带诊断字段：验证目标是从这里推出来的。
        if (internal == QStringLiteral("diagnostics.crashSnapshot")) {
            result.data.insert(QStringLiteral("phase"), QStringLiteral("mod_initialization"));
            result.data.insert(QStringLiteral("matchedRules"),
                               QJsonArray{QStringLiteral("FABRIC_MOD_RESOLUTION")});
            result.data.insert(QStringLiteral("signature"),
                               QStringLiteral("crash:x|phase:mod_initialization"));
        }
        return result;
    }
    AgentToolResult resolveApproval(const QString &, bool approved) override {
        ++resolves;
        if (!approved) {
            AgentToolResult denied;
            denied.status = AgentToolResult::Status::Error;
            denied.summary = QStringLiteral("用户拒绝");
            denied.error.kind = Agent::ErrorKind::ApprovalDenied;
            denied.error.message = denied.summary;
            return denied;
        }
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QStringLiteral("已批准并执行");
        result.data = QJsonObject{
            {QStringLiteral("transactionId"), QStringLiteral("tx-1")},
            {QStringLiteral("workspaceId"), QStringLiteral("ws-1")},
            {QStringLiteral("evidence"),
             QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("E-approved")},
                                    {QStringLiteral("kind"), QStringLiteral("tool")}}}}};
        return result;
    }
    void cancelPending() override {}

    int invokes = 0;
    int resolves = 0;
    bool hardFailure = false;
    /// 非空时每次调用都回这个标准码的失败（钉封口判据）。
    QString failureCode;
    /// 这些工具第一次调用只回审批卡。
    QStringList approvalTools;
    /// 每条 Ok 结果都带上的字段（用来准备 `$from` 能引用的数据）。
    QJsonObject extraData;
    /// 非空时结果带这个里程碑。
    QString milestone;
    Agent::ToolCall lastCall;
};

}  // namespace

void runAgentExecutionControllerTests() {
    // ---------------------------------------------------------------- 游戏内提问那一回合：控制器自己的两个工具也收窄
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        AgentToolAvailability inGame;
        inGame.inGameTurn = true;
        controller.setAvailabilityProvider([inGame] { return inGame; });
        QStringList names;
        for (const QJsonValue &value : controller.schemas()) {
            names.append(value.toObject()
                             .value(QStringLiteral("function"))
                             .toObject()
                             .value(QStringLiteral("name"))
                             .toString());
        }
        check(names.contains(QStringLiteral("workflow_reportBlocked")) &&
                  !names.contains(QStringLiteral("workflow_requestBudget")),
              "执行控制器：游戏内提问那一回合只下发上报阻塞", names.join(QStringLiteral(", ")));
        const AgentToolResult budget = controller.invoke(callFor(
            QStringLiteral("workflow.requestBudget"),
            {{QStringLiteral("tool"), QStringLiteral("logs.search")},
             {QStringLiteral("reason"), QStringLiteral("再看一次")}}));
        check(budget.status == AgentToolResult::Status::Error &&
                  budget.data.value(QStringLiteral("unavailable")).toBool() &&
                  budget.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("unsupported_operation"),
              "执行控制器：游戏内提问那一回合硬调追加预算当场拒绝", budget.summary);
    }
    {
        FakeInnerEngine inner;
        inner.tools.append(QStringLiteral("mods.resolveProject"));
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.setSessionId(QStringLiteral("instance-a"));
        inner.extraData = {{QStringLiteral("projectId"), QStringLiteral("AANobbMI")},
                           {QStringLiteral("versionId"), QStringLiteral("Ql1mFeyg")}};
        const auto resolved = controller.invoke(callFor(
            QStringLiteral("mods.resolveProject"),
            {{QStringLiteral("modId"), QStringLiteral("sodium")}}));
        const auto list = callFor(QStringLiteral("mods.listVersions"),
                                  {{QStringLiteral("projectId"), QStringLiteral("Ql1mFeyg")}});
        const auto invalid = controller.invoke(list);
        check(resolved.status == AgentToolResult::Status::Ok &&
                  invalid.data.value(QStringLiteral("errorCode")) == QLatin1String("invalid_arguments") &&
                  invalid.summary.contains(QStringLiteral("AANobbMI")) && inner.invokes == 1,
              "执行控制器：在派发前拒绝把已解析的版本号当项目号", invalid.summary);
        controller.setSessionId(QStringLiteral("instance-b"));
        check(controller.invoke(list).status == AgentToolResult::Status::Ok && inner.invokes == 2,
              "执行控制器：切换会话后之前的版本号证据失效");
    }
    // ---------------------------------------------------------------- 去重与状态失效
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();

        const Agent::ToolCall read =
            callFor(QStringLiteral("logs.search"), {{QStringLiteral("query"), QStringLiteral("ERROR")}});
        const AgentToolResult first = controller.invoke(read);
        check(first.status == AgentToolResult::Status::Ok && inner.invokes == 1,
              "执行控制器：第一次读照常执行");
        const AgentToolResult again = controller.invoke(read);
        check(inner.invokes == 1, "执行控制器：同参数同状态第二次不派发",
              QString::number(inner.invokes));
        check(again.data.value(QStringLiteral("reusedRepeat")).toBool(),
              "执行控制器：复用结果标 reusedRepeat");
        check(again.summary.contains(QStringLiteral("复用")),
              "执行控制器：复用结果写清未重新执行", again.summary);

        // 参数换一个：照常执行。
        controller.invoke(callFor(QStringLiteral("logs.search"),
                                  {{QStringLiteral("query"), QStringLiteral("OutOfMemory")}}));
        check(inner.invokes == 2, "执行控制器：参数变了就重新执行", QString::number(inner.invokes));

        // 状态变了（写盘成功）：旧缓存作废，同参数再读一次真的会执行。
        controller.invoke(callFor(QStringLiteral("fs.write"),
                                  {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                                   {QStringLiteral("content"), QStringLiteral("body")},
                                   {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));
        const int afterWrite = inner.invokes;
        controller.invoke(read);
        check(inner.invokes == afterWrite + 1,
              "执行控制器：写盘之后状态变了，原来的读可以重跑",
              QString::number(inner.invokes));
    }

    {
        FakeInnerEngine inner;
        inner.tools.append(QStringLiteral("artifact.read"));
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.setSessionId(QStringLiteral("artifact-read-policy"));
        const auto read = callFor(QStringLiteral("artifact_read"),
                                  {{QStringLiteral("artifactId"), QStringLiteral("artifact-test")}});
        const auto first = controller.invoke(read);
        inner.approvalTools.append(QStringLiteral("artifact.read"));
        auto nextRead = read;
        nextRead.id = QStringLiteral("call-artifact-next");
        const auto next = controller.invoke(nextRead);
        check(first.ok() && next.status == AgentToolResult::Status::ApprovalRequired && inner.invokes == 2,
              "#311 同参 artifact 回读重新派发，执行当前外发审批策略");
    }

    // ---------------------------------------------------------------- 写操作与工作区
    {
        // 没有活动事务也没有获批计划（#500）：单步写照常派发，逐次确认由引擎与审批闸判，
        // 不再逼模型为一次改文件开一套 repair.begin → verify → finish。
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        controller.setWorkflow(&workflow);
        controller.beginIncident();

        const AgentToolResult noWorkspace = controller.invoke(
            callFor(QStringLiteral("fs.write"),
                    {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                     {QStringLiteral("content"), QStringLiteral("body")}}));
        check(noWorkspace.status == AgentToolResult::Status::Ok && inner.invokes == 1,
              "#500：没有事务也没有计划时单步写照常派发", noWorkspace.summary);

        const AgentToolResult withWorkspace = controller.invoke(
            callFor(QStringLiteral("fs.write"),
                    {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                     {QStringLiteral("content"), QStringLiteral("body")},
                     {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));
        check(withWorkspace.status == AgentToolResult::Status::Ok && inner.invokes == 2,
              "执行控制器：带 workspaceId 的写放行", withWorkspace.summary);

        // 计划获批之后：写必须落到事务工作区，缺 workspaceId 当场拒，引擎那一层不执行。
        FakeInnerEngine plannedInner;
        AgentWorkflow planned;
        planned.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QList<AgentPlanStep> steps;
        AgentPlanStep beginStep;
        beginStep.tool = QStringLiteral("repair.begin");
        beginStep.arguments =
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}};
        beginStep.reason = QStringLiteral("开事务");
        steps.append(beginStep);
        AgentPlanStep writeStep;
        writeStep.tool = QStringLiteral("fs.write");
        writeStep.arguments = QJsonObject{
            {QStringLiteral("path"), QStringLiteral("config/a.toml")},
            {QStringLiteral("content"), QStringLiteral("body")},
            {QStringLiteral("workspaceId"),
             QJsonObject{{QStringLiteral("$from"),
                          QStringLiteral("step:0.result.data.workspaceId")}}}};
        writeStep.reason = QStringLiteral("改配置");
        steps.append(writeStep);
        AgentPlanStep verifyStep;
        verifyStep.tool = QStringLiteral("logs.search");
        verifyStep.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}};
        verifyStep.reason = QStringLiteral("验证");
        verifyStep.verify = true;
        steps.append(verifyStep);
        QString planProblem;
        check(planned.submitPlan(QStringLiteral("改配置"), steps, &planProblem),
              "#500 夹具：计划可提交", planProblem);
        planned.approvePlan(true);
        AgentExecutionController plannedController;
        plannedController.setEngine(&plannedInner);
        plannedController.setWorkflow(&planned);
        plannedController.beginIncident();

        const AgentToolResult plannedNoWorkspace = plannedController.invoke(
            callFor(QStringLiteral("fs.write"),
                    {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                     {QStringLiteral("content"), QStringLiteral("body")}}));
        check(plannedNoWorkspace.status == AgentToolResult::Status::Error &&
                  plannedNoWorkspace.summary.contains(QStringLiteral("workspaceId")) &&
                  plannedInner.invokes == 0,
              "#500：计划获批之后不带 workspaceId 的写被拒", plannedNoWorkspace.summary);
    }

    // ---------------------------------------------------------------- 预算与追加
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();

        // 崩溃快照：每个故障事件一次。
        controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        // 快照没有可区分参数，所以第二次会先被"重复检测"拦住 —— 那也算没执行；
        // 这里要看的是预算，所以先让状态变一下清掉缓存，再撞预算。
        controller.noteStateChange(QStringLiteral("test"));
        const AgentToolResult second =
            controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(second.status == AgentToolResult::Status::Error &&
                  second.summary.contains(QStringLiteral("预算")),
              "执行控制器：快照预算用完就拒", second.summary);
        check(second.data.value(QStringLiteral("hint")).toString().contains(
                  QStringLiteral("workflow.requestBudget")),
              "执行控制器：拒绝时告诉模型怎么申请");
        // 预算用完归码为 budget_exceeded（不再误标成终止类 unsupported_operation）。
        check(second.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("budget_exceeded"),
              "执行控制器：预算用完标 budget_exceeded",
              second.data.value(QStringLiteral("errorCode")).toString());

        const AgentToolResult granted = controller.invoke(
            callFor(QStringLiteral("workflow.requestBudget"),
                    {{QStringLiteral("tool"), QStringLiteral("diagnostics.crashSnapshot")},
                     {QStringLiteral("reason"), QStringLiteral("换了测试启动之后又崩了一次")},
                     {QStringLiteral("extraCalls"), 1}}));
        check(granted.status == AgentToolResult::Status::Ok &&
                  granted.data.value(QStringLiteral("granted")).toBool(),
              "执行控制器：申请追加预算通过", granted.summary);
        controller.noteStateChange(QStringLiteral("test-2"));
        const AgentToolResult afterGrant =
            controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(afterGrant.status == AgentToolResult::Status::Ok,
              "执行控制器：追加之后能再跑一次", afterGrant.summary);

        // 崩溃快照按**故障事件**计：状态变了也不回额度（一次事故只看一份现场）。
        controller.noteStateChange(QStringLiteral("test"));
        const AgentToolResult afterChange =
            controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(afterChange.status == AgentToolResult::Status::Error,
              "执行控制器：快照按故障事件计，状态变了也不回额度", afterChange.summary);
        // 而按**状态**计的工具（兼容分析）在状态变化之后会回额度。
        controller.invoke(callFor(QStringLiteral("mods.analyzeCompatibility"),
                                  {{QStringLiteral("offline"), true}}));
        const AgentToolResult compatAgain = controller.invoke(
            callFor(QStringLiteral("mods.analyzeCompatibility"),
                    {{QStringLiteral("offline"), true}}));
        check(compatAgain.data.value(QStringLiteral("reusedRepeat")).toBool(),
              "执行控制器：兼容分析同状态同参数直接复用");
        controller.noteStateChange(QStringLiteral("repair"));
        const AgentToolResult compatAfter = controller.invoke(
            callFor(QStringLiteral("mods.analyzeCompatibility"),
                    {{QStringLiteral("offline"), true}}));
        check(compatAfter.status == AgentToolResult::Status::Ok &&
                  !compatAfter.data.value(QStringLiteral("reusedRepeat")).toBool(),
              "执行控制器：状态变了之后兼容分析重新跑", compatAfter.summary);
    }

    // ---------------------------------------------------------------- B3 预算可见化与自动追加
    {
        // 每条结果都带回这个工具的额度；不限次的工具不带这一份。
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();

        const AgentToolResult search = controller.invoke(callFor(
            QStringLiteral("logs.search"), {{QStringLiteral("query"), QStringLiteral("ERROR")}}));
        const QJsonObject budget = search.data.value(QStringLiteral("budget")).toObject();
        check(search.status == AgentToolResult::Status::Ok &&
                  budget.value(QStringLiteral("tool")).toString() == QStringLiteral("logs.search") &&
                  budget.value(QStringLiteral("used")).toInt() == 1 &&
                  budget.value(QStringLiteral("limit")).toInt() == 6 &&
                  budget.value(QStringLiteral("remaining")).toInt() == 5,
              "B3：结果带 data.budget（used/limit/remaining）",
              QString::fromUtf8(QJsonDocument(budget).toJson(QJsonDocument::Compact)));

        const AgentToolResult unlimited = controller.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            {{QStringLiteral("projectId"), QStringLiteral("AANobbMI")}}));
        check(unlimited.status == AgentToolResult::Status::Ok &&
                  !unlimited.data.contains(QStringLiteral("budget")),
              "B3：不限次的工具不带 data.budget", unlimited.summary);
    }
    {
        // 用尽：报错里给一条不用申请额度就能走的路，剩余额度也写在结果里。
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        AgentExecutionController::Limits limits = AgentExecutionController::Limits::defaults();
        limits.perTool.insert(QStringLiteral("logs.search"), 1);
        limits.perTool.insert(QStringLiteral("mods.analyzeCompatibility"), 1);
        controller.setLimits(limits);
        controller.beginIncident();

        controller.invoke(callFor(QStringLiteral("logs.search"),
                                  {{QStringLiteral("query"), QStringLiteral("ERROR")}}));
        const AgentToolResult searchExhausted = controller.invoke(callFor(
            QStringLiteral("logs.search"), {{QStringLiteral("query"), QStringLiteral("OutOfMemory")}}));
        const QString searchHint = searchExhausted.data.value(QStringLiteral("hint")).toString();
        check(searchExhausted.status == AgentToolResult::Status::Error &&
                  searchHint.contains(QStringLiteral("artifact.search")) &&
                  searchHint.contains(QStringLiteral("logArtifactId")) &&
                  searchExhausted.data.value(QStringLiteral("budget")).toObject()
                          .value(QStringLiteral("remaining")).toInt() == 0,
              "B3：logs.search 用尽时给替代路径，剩余额度为 0", searchHint);

        controller.invoke(callFor(QStringLiteral("mods.analyzeCompatibility"),
                                  {{QStringLiteral("offline"), true}}));
        const AgentToolResult compatExhausted = controller.invoke(callFor(
            QStringLiteral("mods.analyzeCompatibility"), {{QStringLiteral("offline"), false}}));
        const QString compatHint = compatExhausted.data.value(QStringLiteral("hint")).toString();
        check(compatExhausted.status == AgentToolResult::Status::Error &&
                  compatHint.contains(QStringLiteral("mods.listIssues")) &&
                  compatHint.contains(QStringLiteral("mods.dependencyGraph")),
              "B3：兼容分析用尽时指向 mods.listIssues / mods.dependencyGraph", compatHint);
    }
    {
        // 自动追加：只读工具在自动审批/完全访问档一次给 2 次；逐项确认与写类工具按请求的次数批。
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        AgentExecutionController::Limits limits = AgentExecutionController::Limits::defaults();
        limits.perTool.insert(QStringLiteral("logs.search"), 1);
        limits.perTool.insert(QStringLiteral("instance.testLaunch"), 1);
        controller.setLimits(limits);
        controller.beginIncident();
        controller.invoke(callFor(QStringLiteral("logs.search"),
                                  {{QStringLiteral("query"), QStringLiteral("ERROR")}}));

        const AgentToolResult askGrant = controller.invoke(callFor(
            QStringLiteral("workflow.requestBudget"),
            {{QStringLiteral("tool"), QStringLiteral("logs.search")},
             {QStringLiteral("reason"), QStringLiteral("同一条日志要换关键词再搜一遍")},
             {QStringLiteral("extraCalls"), 3}}));
        check(askGrant.status == AgentToolResult::Status::Ok &&
                  !askGrant.data.value(QStringLiteral("autoApproved")).toBool() &&
                  askGrant.data.value(QStringLiteral("extraCalls")).toInt() == 3,
              "B3：逐项确认档按请求的次数批", askGrant.summary);

        controller.setPermissionMode(AgentPermissionMode::Auto);
        const AgentToolResult autoGrant = controller.invoke(callFor(
            QStringLiteral("workflow.requestBudget"),
            {{QStringLiteral("tool"), QStringLiteral("logs.search")},
             {QStringLiteral("reason"), QStringLiteral("还差一段没搜到")},
             {QStringLiteral("extraCalls"), 5}}));
        check(autoGrant.status == AgentToolResult::Status::Ok &&
                  autoGrant.data.value(QStringLiteral("autoApproved")).toBool() &&
                  autoGrant.data.value(QStringLiteral("extraCalls")).toInt() == 2 &&
                  autoGrant.data.value(QStringLiteral("requestedCalls")).toInt() == 5,
              "B3：自动审批档只读工具自动放行，一次给 2 次", autoGrant.summary);

        // 批到的额度当场生效：limit 1 + 3 + 2 = 6，已经用掉 1 次。
        const AgentToolResult afterGrant = controller.invoke(callFor(
            QStringLiteral("logs.search"), {{QStringLiteral("query"), QStringLiteral("OutOfMemory")}}));
        const QJsonObject budget = afterGrant.data.value(QStringLiteral("budget")).toObject();
        check(afterGrant.status == AgentToolResult::Status::Ok &&
                  budget.value(QStringLiteral("limit")).toInt() == 6 &&
                  budget.value(QStringLiteral("used")).toInt() == 2 &&
                  budget.value(QStringLiteral("remaining")).toInt() == 4,
              "B3：追加的额度写进 data.budget", afterGrant.summary);

        controller.setPermissionMode(AgentPermissionMode::Full);
        const AgentToolResult writeGrant = controller.invoke(callFor(
            QStringLiteral("workflow.requestBudget"),
            {{QStringLiteral("tool"), QStringLiteral("instance.testLaunch")},
             {QStringLiteral("reason"), QStringLiteral("改完再验一次")},
             {QStringLiteral("extraCalls"), 1}}));
        check(writeGrant.status == AgentToolResult::Status::Ok &&
                  !writeGrant.data.value(QStringLiteral("autoApproved")).toBool() &&
                  writeGrant.data.value(QStringLiteral("extraCalls")).toInt() == 1,
              "B3：写类工具不自动放行", writeGrant.summary);
    }

    // ---------------------------------------------------------------- 参数校验与计划纠错
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        controller.setWorkflow(&workflow);
        controller.beginIncident();

        // 少字段：直接拒，并说是哪个字段。
        const AgentToolResult missing = controller.invoke(callFor(
            QStringLiteral("workflow.submitPlan"),
            {{QStringLiteral("steps"), QJsonArray{}}}));
        check(missing.status == AgentToolResult::Status::Error &&
                  missing.summary.contains(QStringLiteral("goal")),
              "执行控制器：计划缺 goal 被本地拒并指出字段", missing.summary);
        check(inner.invokes == 0, "执行控制器：不合法的计划没有派发到引擎");

        // 自动纠错只给一次：第二次不合法就封口。
        const AgentToolResult secondTry = controller.invoke(callFor(
            QStringLiteral("workflow.submitPlan"),
            {{QStringLiteral("goal"), QStringLiteral("修一下")},
             {QStringLiteral("steps"), QJsonArray{}}}));
        check(secondTry.status == AgentToolResult::Status::Error,
              "执行控制器：第二次不合法的计划仍被拒", secondTry.summary);
        // 第三次（含第一次）再提交：预算只剩一次纠错，这里已经用完 —— 换一个
        // 仍然不合法的形状，验证拒绝理由变成"不再接受"。
        QJsonObject badStep{{QStringLiteral("tool"), QStringLiteral("logs.search")}};
        const AgentToolResult thirdTry = controller.invoke(callFor(
            QStringLiteral("workflow.submitPlan"),
            {{QStringLiteral("goal"), QStringLiteral("再修一下")},
             {QStringLiteral("steps"), QJsonArray{badStep}}}));
        check(thirdTry.status == AgentToolResult::Status::Error &&
                  thirdTry.summary.contains(QStringLiteral("不再接受")),
              "执行控制器：自动纠错用完就拒绝继续提交", thirdTry.summary);
        // 文案要指向真正能走通的那条路：这时计划未批准、阶段也不是 Blocked，
        // 直接叫模型去 workflow.finish 只会再撞一次完成闸。
        check(thirdTry.summary.contains(QStringLiteral("workflow.reportBlocked")) &&
                  !thirdTry.summary.contains(QStringLiteral("workflow.finish")),
              "执行控制器：纠错用完时提示改用 workflow.reportBlocked", thirdTry.summary);
        check(thirdTry.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("unsupported_operation"),
              "执行控制器：计划纠错用尽的码是 unsupported_operation",
              thirdTry.data.value(QStringLiteral("errorCode")).toString());
        check(thirdTry.data.contains(QStringLiteral("retryable")) &&
                  thirdTry.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("unsupported_operation"),
              "执行控制器：拦截结果自带错误码语义（retryable/terminal 一起给出）",
              QString::fromUtf8(QJsonDocument(thirdTry.data).toJson(QJsonDocument::Compact)));
    }

    // ---------------------------------------------------------------- 拦截点的标准 errorCode
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();

        const AgentToolResult unknownTool =
            controller.invoke(callFor(QStringLiteral("no.such.tool"), {}));
        check(unknownTool.status == AgentToolResult::Status::Error &&
                  unknownTool.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("unsupported_operation"),
              "执行控制器：未知工具标 unsupported_operation",
              unknownTool.data.value(QStringLiteral("errorCode")).toString());

        const AgentToolResult badArgs = controller.invoke(callFor(
            QStringLiteral("logs.search"), {{QStringLiteral("query"), 42}}));
        check(badArgs.status == AgentToolResult::Status::Error &&
                  badArgs.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "执行控制器：参数校验失败标 invalid_arguments",
              badArgs.data.value(QStringLiteral("errorCode")).toString());

        AgentWorkflow workflow;
        // 生产里没有只读会话了；把白名单收窄成一条，钉住「白名单拒掉的没派发」这条分支。
        AgentSkill restricted = AgentSkillRegistry::find(QStringLiteral("general"));
        restricted.allowedTools = QStringList{QStringLiteral("diagnostics.startup")};
        workflow.setSkill(restricted);
        controller.setWorkflow(&workflow);
        const AgentToolResult notAllowed = controller.invoke(callFor(
            QStringLiteral("mods.setEnabled"),
            {{QStringLiteral("fileName"), QStringLiteral("a.jar")},
             {QStringLiteral("enabled"), false}}));
        check(notAllowed.status == AgentToolResult::Status::Error &&
                  notAllowed.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("unsupported_operation"),
              "执行控制器：模式白名单拒绝标 unsupported_operation",
              notAllowed.data.value(QStringLiteral("errorCode")).toString());
    }

    // ---------------------------------------------------------------- 硬错误封口
    {
        FakeInnerEngine inner;
        inner.hardFailure = true;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();

        const Agent::ToolCall call =
            callFor(QStringLiteral("mods.analyzeCompatibility"), {{QStringLiteral("offline"), true}});
        const AgentToolResult first = controller.invoke(call);
        check(first.status == AgentToolResult::Status::Error && inner.invokes == 1,
              "执行控制器：第一次硬错误照常派发");
        const AgentToolResult again = controller.invoke(call);
        check(inner.invokes == 1, "执行控制器：硬错误之后同样的调用不再执行",
              QString::number(inner.invokes));
        check(again.summary.contains(QStringLiteral("未再执行")),
              "执行控制器：封口时说清原因", again.summary);

        // 状态变化之后允许再试一次（可能环境已经不同）。
        controller.noteStateChange(QStringLiteral("repair"));
        controller.invoke(call);
        check(inner.invokes == 2, "执行控制器：状态变化之后硬错误封口解除",
              QString::number(inner.invokes));
    }

    // ---------------------------------------------------------------- 缺上下文不封口
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();

        const Agent::ToolCall call =
            callFor(QStringLiteral("logs.search"), {{QStringLiteral("query"), QStringLiteral("ERROR")}});
        inner.failureCode = QStringLiteral("missing_required_context");
        const AgentToolResult first = controller.invoke(call);
        check(first.status == AgentToolResult::Status::Error && inner.invokes == 1,
              "缺上下文：第一次照常派发", first.summary);
        check(first.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("missing_required_context"),
              "缺上下文：结果带 missing_required_context",
              first.data.value(QStringLiteral("errorCode")).toString());

        // 补齐上下文（这里是场景变了）之后同一份调用还能跑：不封口。
        inner.failureCode.clear();
        const AgentToolResult second = controller.invoke(call);
        check(inner.invokes == 2 && second.status == AgentToolResult::Status::Ok,
              "缺上下文：补齐之后同一调用真的执行了", second.summary);
    }

    // ---------------------------------------------------------------- 原地重试类失败不立即封口
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();

        const Agent::ToolCall call = callFor(
            QStringLiteral("repair.begin"),
            {{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}});
        inner.failureCode = QStringLiteral("transaction_conflict");
        controller.invoke(call);
        controller.invoke(call);
        check(inner.invokes == 2,
              "原地重试：事务冲突不封口，同一步可以原样重发", QString::number(inner.invokes));
        controller.invoke(call);
        check(inner.invokes == 3, "原地重试：第三次仍然执行", QString::number(inner.invokes));
        const AgentToolResult sealed = controller.invoke(call);
        check(inner.invokes == 3 && sealed.summary.contains(QStringLiteral("未再执行")),
              "原地重试：次数用完才封口", sealed.summary);
    }

    // ---------------------------------------------------------------- 计划获批解除封口
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        controller.setWorkflow(&workflow);
        controller.beginIncident();

        const Agent::ToolCall begin = callFor(
            QStringLiteral("repair.begin"),
            {{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}});
        inner.failureCode = QStringLiteral("not_found");
        controller.invoke(begin);
        const AgentToolResult sealed = controller.invoke(begin);
        check(inner.invokes == 1 && sealed.summary.contains(QStringLiteral("未再执行")),
              "计划获批：先前那一发已经被封口", sealed.summary);

        // 计划获批 = 用户重新给了执行许可：封口作废，同一份调用能再跑。
        inner.failureCode.clear();
        QJsonObject legalStep{
            {QStringLiteral("tool"), QStringLiteral("logs.search")},
            {QStringLiteral("arguments"),
             QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}}},
            {QStringLiteral("reason"), QStringLiteral("看一眼日志")}};
        const AgentToolResult plan = controller.invoke(callFor(
            QStringLiteral("workflow.submitPlan"),
            {{QStringLiteral("goal"), QStringLiteral("修一下")},
             {QStringLiteral("steps"), QJsonArray{legalStep}}}));
        check(plan.status == AgentToolResult::Status::Ok,
              "计划获批夹具：计划提交成功", plan.summary);
        const int invokesBeforeRetry = inner.invokes;
        const AgentToolResult afterPlan = controller.invoke(begin);
        check(inner.invokes == invokesBeforeRetry + 1 &&
                  afterPlan.status == AgentToolResult::Status::Ok,
              "计划获批：先前被封口的调用能再执行", afterPlan.summary);
    }

    // ---------------------------------------------------------------- 封口签名用解析后的参数
    {
        FakeInnerEngine inner;
        inner.approvalTools = {QStringLiteral("repair.begin")};
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentCompositeToolEngine composite;
        composite.addEngine(&inner);
        composite.setWorkflow(&workflow);
        AgentExecutionController controller;
        controller.setEngine(&composite);
        controller.setWorkflow(&workflow);
        controller.beginIncident();

        QList<AgentPlanStep> steps;
        AgentPlanStep beginStep;
        beginStep.tool = QStringLiteral("repair.begin");
        beginStep.arguments =
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}};
        beginStep.reason = QStringLiteral("开事务");
        steps.append(beginStep);
        AgentPlanStep writeStep;
        writeStep.tool = QStringLiteral("fs.write");
        writeStep.arguments = QJsonObject{
            {QStringLiteral("path"), QStringLiteral("config/a.toml")},
            {QStringLiteral("content"), QStringLiteral("body")},
            {QStringLiteral("workspaceId"),
             QJsonObject{{QStringLiteral("$from"),
                          QStringLiteral("step:0.result.data.workspaceId")}}}};
        writeStep.reason = QStringLiteral("改配置");
        steps.append(writeStep);
        AgentPlanStep verifyStep;
        verifyStep.tool = QStringLiteral("logs.search");
        verifyStep.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}};
        verifyStep.reason = QStringLiteral("验证");
        verifyStep.verify = true;
        steps.append(verifyStep);
        QString planProblem;
        check(workflow.submitPlan(QStringLiteral("封口签名"), steps, &planProblem),
              "封口签名夹具：计划可提交", planProblem);
        workflow.approvePlan(true);

        // 计划覆盖第 1 步（工具名与整份参数都对得上）：复合层直接放行，不再出卡；
        // 放行的结果照样入账，下一步的 `$from` 才取得到 workspaceId。
        const AgentToolResult begun = controller.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}}));
        check(begun.status == AgentToolResult::Status::Ok,
              "封口签名夹具：计划覆盖 repair.begin，直接执行并留下结果", begun.summary);

        // 模型这一发不带 workspaceId：它来自计划里的 `$from`，解析后才有。
        const Agent::ToolCall write = callFor(
            QStringLiteral("fs.write"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("content"), QStringLiteral("body")}});
        inner.failureCode = QStringLiteral("not_found");
        const AgentToolResult failed = controller.invoke(write);
        check(failed.status == AgentToolResult::Status::Error,
              "封口签名：写回不可重试的错", failed.summary);
        const int invokesAfterFailure = inner.invokes;

        // 同一份模型调用再来一次：封口记的是模型原始那一发（参数被 `$from` 改写过时不能按
        // 改写后的签名封，否则同批的兄弟调用会被连坐），所以照样直接拒、不再派发。
        inner.failureCode.clear();
        const AgentToolResult again = controller.invoke(write);
        check(inner.invokes == invokesAfterFailure &&
                  again.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments") &&
                  again.data.value(QStringLiteral("planStep")).toInt() == 2 &&
                  again.data.value(QStringLiteral("previousErrorCode")).toString() ==
                      QStringLiteral("not_found"),
              "封口签名：参数被计划改写过时封模型原始那一发，并带回上一次的错误码",
              again.summary);

        // 兄弟调用（同一工具、静态参数不同）不是这一步：参数不被改写，也不会被连坐封口。
        const Agent::ToolCall sibling = callFor(
            QStringLiteral("fs.write"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/b.toml")},
                        {QStringLiteral("content"), QStringLiteral("body")},
                        {QStringLiteral("workspaceId"), QStringLiteral("ws-literal")}});
        const AgentToolResult siblingResult = controller.invoke(sibling);
        check(!siblingResult.data.contains(QStringLiteral("previousErrorCode")) &&
                  !siblingResult.summary.contains(QStringLiteral("上次已失败")),
              "封口签名：同批的兄弟调用不被连坐封口", siblingResult.summary);
        if (inner.invokes == invokesAfterFailure + 1) {
            check(inner.lastCall.arguments.value(QStringLiteral("workspaceId")).toString() ==
                      QStringLiteral("ws-literal"),
                  "封口签名：兄弟调用的参数没被计划那一步改写");
        }
    }

    // ---------------------------------------------------------------- 阻塞上报与状态机
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        controller.setWorkflow(&workflow);
        controller.beginIncident();

        check(controller.phase() == AgentExecutionController::Phase::Collecting,
              "执行控制器：一开始是 collecting");
        controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(controller.phase() == AgentExecutionController::Phase::Diagnosing,
              "执行控制器：跑过诊断就是 diagnosing");
        check(controller.evidenceIds() == QStringList{QStringLiteral("E1")},
              "执行控制器：证据 id 记进了账", controller.evidenceIds().join(QStringLiteral(",")));

        // 计划提交成功 → solution_ready。
        QString problem;
        QList<AgentPlanStep> steps;
        AgentPlanStep verifyStep;
        verifyStep.tool = QStringLiteral("logs.search");
        verifyStep.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}};
        verifyStep.reason = QStringLiteral("验证");
        verifyStep.verify = true;
        steps.append(verifyStep);
        AgentPlanStep repairStep;
        repairStep.tool = QStringLiteral("mods.setEnabled");
        repairStep.arguments = QJsonObject{{QStringLiteral("fileName"), QStringLiteral("x.jar")},
                                           {QStringLiteral("enabled"), false}};
        repairStep.reason = QStringLiteral("停用");
        steps.append(repairStep);
        check(workflow.submitPlan(QStringLiteral("修一下"), steps, &problem),
              "执行控制器夹具：计划可提交", problem);
        // 用一份**参数合法**的计划调用推进阶段（假引擎回 Ok）。
        QJsonObject legalStep{
            {QStringLiteral("tool"), QStringLiteral("logs.search")},
            {QStringLiteral("arguments"),
             QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}}},
            {QStringLiteral("reason"), QStringLiteral("验证")},
            {QStringLiteral("verify"), true}};
        const AgentToolResult planOk = controller.invoke(callFor(
            QStringLiteral("workflow.submitPlan"),
            {{QStringLiteral("goal"), QStringLiteral("修一下")},
             {QStringLiteral("steps"), QJsonArray{legalStep}}}));
        check(planOk.status == AgentToolResult::Status::Ok,
              "执行控制器：合法计划派发到引擎", planOk.summary);

        check(controller.phase() == AgentExecutionController::Phase::SolutionReady,
              "执行控制器：计划提交后是 solution_ready",
              controller.phaseName());

        // 缺能力：上报阻塞，阶段转 Blocked，并记下要什么能力。
        const AgentToolResult blocked = controller.invoke(callFor(
            QStringLiteral("workflow.reportBlocked"),
            {{QStringLiteral("task"), QStringLiteral("upgrade_fabric_loader")},
             {QStringLiteral("reason"), QStringLiteral("missing_capability")},
             {QStringLiteral("requiredCapability"), QStringLiteral("loader.install")},
             {QStringLiteral("detail"), QStringLiteral("需要 Loader >= 0.20.1")}}));
        check(blocked.status == AgentToolResult::Status::Ok &&
                  controller.phase() == AgentExecutionController::Phase::Blocked,
              "执行控制器：上报阻塞后阶段是 blocked", controller.phaseName());
        check(controller.blockedReport().value(QStringLiteral("requiredCapability")).toString() ==
                  QStringLiteral("loader.install"),
              "执行控制器：阻塞里记下缺的能力");
        check(controller.statusLine().contains(QStringLiteral("缺少能力")),
              "执行控制器：状态行写清缺能力", controller.statusLine());
        // 428：工作流进行中时整行只有一个「阶段：」，且不露内部名。
        const QString shown = controller.statusLine(workflow.statusLine());
        check(shown.count(QStringLiteral("阶段：")) == 1 && shown.contains(QStringLiteral("缺少能力")),
              "执行控制器：工作流进行中状态行只有一个「阶段：」", shown);
        check(!shown.contains(QStringLiteral("collect")) && !shown.contains(QStringLiteral("blocked")),
              "执行控制器：状态行不露英文阶段名", shown);
        const AgentExecutionController idle;
        check(idle.statusLine() == QStringLiteral("阶段：收集信息"),
              "执行控制器：没有工作流时阶段用显示名", idle.statusLine());

        // 阻塞之后再跑诊断也不会把阶段拉回 diagnosing。
        const int before = inner.invokes;
        controller.invoke(callFor(QStringLiteral("logs.search"),
                                  {{QStringLiteral("query"), QStringLiteral("OTHER")}}));
        check(inner.invokes == before + 1 &&
                  controller.phase() == AgentExecutionController::Phase::Blocked,
              "执行控制器：阻塞期间仍能查，但阶段不回到 diagnosing",
              controller.phaseName());
    }

    // ---------------------------------------------------------------- 白名单与未知工具
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        AgentWorkflow workflow;
        // 生产里那一份白名单不含这条以外的工具；把白名单收窄成一条，钉住控制器这层的拦截。
        AgentSkill narrow = AgentSkillRegistry::find(QStringLiteral("general"));
        narrow.allowedTools = QStringList{QStringLiteral("diagnostics.startup")};
        workflow.setSkill(narrow);
        controller.setWorkflow(&workflow);
        controller.beginIncident();

        const AgentToolResult write = controller.invoke(
            callFor(QStringLiteral("fs.write"),
                    {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                     {QStringLiteral("content"), QStringLiteral("body")},
                     {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));
        check(write.status == AgentToolResult::Status::Error &&
                  write.summary.contains(QStringLiteral("在当前会话中不可用")),
              "执行控制器：白名单外的写在控制器这层就拒", write.summary);
        check(inner.invokes == 0, "执行控制器：白名单拒掉的没派发");

        const AgentToolResult unknown = controller.invoke(callFor(QStringLiteral("command.run")));
        check(unknown.status == AgentToolResult::Status::Error &&
                  unknown.summary.contains(QStringLiteral("未知工具")),
              "执行控制器：未知工具给出明确答复", unknown.summary);

        // #290：名字打错或写成下划线时，把最相近的线上名一起给出来。
        // #294-3：建议只在**当前白名单里真有**的工具里挑（这份窄白名单只有 diagnostics.startup，
        // logs.tail 被禁了就不该被推荐）。
        const AgentToolResult typo = controller.invoke(callFor(QStringLiteral("logs.taill")));
        check(typo.status == AgentToolResult::Status::Error &&
                  !typo.summary.contains(QStringLiteral("logs_tail")),
              "#294-3 白名单外的工具不当拼写建议", typo.summary);
        {
            FakeInnerEngine wide;
            wide.tools.append(QStringLiteral("logs.tail"));
            AgentExecutionController open;
            open.setEngine(&wide);
            AgentWorkflow openWorkflow;
            openWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
            open.setWorkflow(&openWorkflow);
            open.beginIncident();
            const AgentToolResult suggested = open.invoke(callFor(QStringLiteral("logs.taill")));
            check(suggested.status == AgentToolResult::Status::Error &&
                      suggested.summary.contains(QStringLiteral("logs_tail")),
                  "#290/#294-3 白名单里的工具照旧给出最相近的线上名", suggested.summary);
            // 只剩一种会话后白名单是全部内置工具：play.* 也能被推荐（#317 E3）。
            AgentExecutionController play;
            play.setEngine(&wide);
            play.setWorkflow(&openWorkflow);
            play.beginIncident();
            const AgentToolResult playHit = play.invoke(callFor(QStringLiteral("play.launchh")));
            check(playHit.status == AgentToolResult::Status::Error &&
                      playHit.summary.contains(QStringLiteral("play_launch")),
                  "#294-3 唯一会话也推荐 play_launch", playHit.summary);
        }
        const AgentToolResult far = controller.invoke(callFor(QStringLiteral("zzzzzzzzzz")));
        check(far.status == AgentToolResult::Status::Error &&
                  !far.summary.contains(QStringLiteral("是不是想用")),
              "#290 差得远的名字不给建议", far.summary);

        // #294-6：未知工具也要按失败分类记账、并且带一句给玩家看的卡上说明；
        // 详情文本不能用给模型的那句原话，也不露 `rejectedBy`。
        check(unknown.data.contains(QStringLiteral("cardReason")) &&
                  unknown.data.contains(QStringLiteral("retryable")) &&
                  unknown.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("unsupported_operation"),
              "#294-6 未知工具：带 `cardReason` 与分类字段",
              QString::fromUtf8(QJsonDocument(unknown.data).toJson(QJsonDocument::Compact)));
        const AgentToolDetailText::CardText unknownCard = AgentToolDetailText::cardText(
            QStringLiteral("command.run"), false, unknown.error.kind, unknown.summary,
            unknown.data);
        check(unknownCard.summary == unknown.data.value(QStringLiteral("cardReason")).toString() &&
                  !unknownCard.detail.contains(QStringLiteral("executionController")),
              "#294-6 未知工具：卡上不露内部原句与 rejectedBy",
              unknownCard.summary + QLatin1Char('/') + unknownCard.detail);
    }

    // ---------------------------------------------------------------- R7/R12：证据仍有效
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();

        QString fingerprint = QStringLiteral("fp-1");
        AgentRepairState::State state;
        state.incidentId = QStringLiteral("incident-test");
        state.stage = QStringLiteral("collecting");
        controller.setRepairState(QStringLiteral("session-test"), state,
                                  [&fingerprint] { return fingerprint; });

        // 先用崩溃快照定下诊断与验证目标（它有按故障事件的预算，只采一次）。
        const AgentToolResult snapshot =
            controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(snapshot.status == AgentToolResult::Status::Ok && inner.invokes == 1,
              "R7：采集类工具第一次照常执行");
        check(controller.repairState().evidence.size() == 1 &&
                  controller.repairState().evidence.constBegin()->fingerprint ==
                      QStringLiteral("fp-1"),
              "R7：采到的证据带着现场指纹");
        check(controller.repairState().requiredMilestone == QStringLiteral("main_menu"),
              "R12：采到崩溃快照后按故障类型定下验证目标",
              controller.repairState().requiredMilestone);

        // 复用用没有按次预算的采集类工具验：loader.inspect。
        const Agent::ToolCall collect = callFor(QStringLiteral("loader.inspect"));
        controller.invoke(collect);
        check(inner.invokes == 2, "R7：第二个采集类工具也照常执行",
              QString::number(inner.invokes));

        // 现场没变 + 换了一轮（epoch 变了、去重缓存清了）→ 仍然复用证据，不重跑。
        controller.noteStateChange(QStringLiteral("after-write"));
        const AgentToolResult reused = controller.invoke(collect);
        check(inner.invokes == 2 && reused.data.value(QStringLiteral("reusedEvidence")).toBool(),
              "R7：现场没变时「继续」不重采同一份证据",
              QStringLiteral("invokes=%1").arg(inner.invokes));
        check(reused.summary.contains(QStringLiteral("未重新采集")),
              "R7：复用写清没有重新采集", reused.summary);
        check(!reused.data.contains(QStringLiteral("versions")),
              "R7：复用走短结果，不把整份旧结果再塞一遍上下文");

        // 现场变了 → 必须重采（宁可多采一次，不拿过期证据下结论）。
        fingerprint = QStringLiteral("fp-2");
        controller.noteStateChange(QStringLiteral("mods-changed"));
        const AgentToolResult recollected = controller.invoke(collect);
        check(inner.invokes == 3 &&
                  !recollected.data.value(QStringLiteral("reusedEvidence")).toBool(),
              "R7：现场变了就重采", QStringLiteral("invokes=%1").arg(inner.invokes));

        // 指纹算不出来（空串）时按"不确定"处理，不当成没变。
        fingerprint.clear();
        controller.noteStateChange(QStringLiteral("fingerprint-unavailable"));
        controller.invoke(collect);
        check(inner.invokes == 4, "R7：指纹为空时不冒充「没变」",
              QString::number(inner.invokes));

        // 非采集类工具不受影响。
        controller.invoke(callFor(QStringLiteral("logs.search"),
                                  {{QStringLiteral("query"), QStringLiteral("x")}}));
        check(inner.invokes == 5, "R7：非采集类工具照常执行",
              QString::number(inner.invokes));
    }

    // ---------------------------------------------------------------- #217 已知写操作按工具域复用
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();
        QString fingerprint = QStringLiteral("fp-1");
        AgentRepairState::State state;
        state.incidentId = QStringLiteral("incident-domain");
        state.stage = QStringLiteral("collecting");
        controller.setRepairState(QStringLiteral("session-domain"), state,
                                  [&fingerprint] { return fingerprint; });
        controller.invoke(callFor(QStringLiteral("loader.inspect")));
        controller.invoke(callFor(QStringLiteral("mods.analyzeCompatibility")));
        check(inner.invokes == 2, "R22：两个采集工具先各采一次");

        fingerprint = QStringLiteral("fp-2");
        controller.noteStateChange(QStringLiteral("mods.setEnabled"));
        const AgentToolResult loaderAfter = controller.invoke(callFor(QStringLiteral("loader.inspect")));
        const AgentToolResult modsAfter = controller.invoke(callFor(QStringLiteral("mods.analyzeCompatibility")));
        check(inner.invokes == 3 &&
                  loaderAfter.data.value(QStringLiteral("reusedEvidence")).toBool() &&
                  loaderAfter.data.value(QStringLiteral("newInformation")).isBool() &&
                  !loaderAfter.data.value(QStringLiteral("newInformation")).toBool() &&
                  loaderAfter.data.value(QStringLiteral("stateChange")).toString() ==
                      QStringLiteral("mods.setEnabled"),
              "R22：已知只改模组时 loader.inspect 沿用旧证据并说明没有新信息",
              QStringLiteral("invokes=%1").arg(inner.invokes));
        check(!modsAfter.data.value(QStringLiteral("reusedEvidence")).toBool(),
              "R22：改了模组后 mods.analyzeCompatibility 仍要重采");
        check(controller.repairState().evidence.size() == 2,
              "R22：复用不追加第二条同名证据", QString::number(controller.repairState().evidence.size()));

        // 未知原因（外部改动/旧状态）仍按整个现场指纹变化处理，不能猜。
        fingerprint = QStringLiteral("fp-3");
        controller.noteStateChange(QStringLiteral("mods-changed"));
        const AgentToolResult unknownAfter = controller.invoke(callFor(QStringLiteral("loader.inspect")));
        check(!unknownAfter.data.value(QStringLiteral("reusedEvidence")).toBool() &&
                  inner.invokes == 4,
              "R22：未知现场变化不按工具域复用", QString::number(inner.invokes));
    }

    // ---------------------------------------------------------------- #221 第 4 项：证据不跨会话
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();
        const Agent::ToolCall collect = callFor(QStringLiteral("loader.inspect"));
        const auto fingerprint = [] { return QStringLiteral("fp-1"); };

        // 会话 A：采到证据，同一会话里再问一次就走复用。
        controller.setRepairState(
            QStringLiteral("session-a"),
            AgentRepairState::fresh(QStringLiteral("session-a"), QStringLiteral("inst-1"),
                                    QStringLiteral("crash-rescue")),
            fingerprint);
        controller.invoke(collect);
        check(inner.invokes == 1, "第 4 项：会话 A 的采集工具真的执行",
              QString::number(inner.invokes));
        controller.noteStateChange(QStringLiteral("same-session"));
        check(controller.invoke(collect).data.value(QStringLiteral("reusedEvidence")).toBool(),
              "第 4 项：会话 A 内照旧复用证据");

        // 新建会话 B：状态文件缺失 → 入口给 fresh()；就算调用方误把 A 的旧状态递进来，
        // 状态上记着它属于 session-a，控制器也不能让 B 复用 A 的证据。
        const AgentRepairState::State staleA = controller.repairState();
        check(!staleA.evidence.isEmpty(), "第 4 项：A 的证据记在账上");
        const AgentRepairState::State sessionB = AgentRepairState::stateForSession(
            AgentRepairState::State{}, QStringLiteral("session-b"), QStringLiteral("inst-1"),
            QStringLiteral("crash-rescue"));
        controller.beginIncident();
        controller.setRepairState(QStringLiteral("session-b"), staleA, fingerprint);
        const AgentToolResult rerun = controller.invoke(collect);
        check(inner.invokes == 2 &&
                  !rerun.data.value(QStringLiteral("reusedEvidence")).toBool(),
              "第 4 项：换到会话 B 后采集工具必须真的重新执行（不认 A 的旧状态）",
              QStringLiteral("invokes=%1").arg(inner.invokes));

        // 走正常入口（fresh 状态）也一样：B 里第一次采集照常执行。
        controller.beginIncident();
        controller.setRepairState(QStringLiteral("session-b"), sessionB, fingerprint);
        controller.invoke(collect);
        check(inner.invokes == 3, "第 4 项：B 自己的第一次采集也照常执行",
              QString::number(inner.invokes));

        // 切回 A（同一条会话、同一份状态）时证据还在，能接着复用。
        controller.beginIncident();
        controller.setRepairState(QStringLiteral("session-a"), staleA, fingerprint);
        controller.invoke(collect);
        check(inner.invokes == 3 &&
                  controller.repairState().evidence.size() == 1,
              "第 4 项：切回原会话不丢它自己的证据",
              QString::number(inner.invokes));
    }

    // ---------------------------------------------------------------- R11：错误封口按码
    {
        FakeInnerEngine inner;
        inner.hardFailure = true;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();
        const Agent::ToolCall call =
            callFor(QStringLiteral("logs.search"),
                    {{QStringLiteral("query"), QStringLiteral("ERROR")}});
        const AgentToolResult first = controller.invoke(call);
        check(AgentToolError::isTerminal(first),
              "R11：无码的工具错按终止处理（不猜成可重试）",
              first.data.value(QStringLiteral("errorCode")).toString());
        controller.invoke(call);
        check(inner.invokes == 1, "R11：终止错误不执行第二次",
              QString::number(inner.invokes));
    }

    // ---------------------------------------------------------------- R7：事务与验证记录
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();
        QList<AgentRepairState::State> saved;
        controller.setRepairState(QStringLiteral("session-tx"), AgentRepairState::State{},
                                  [] { return QString(); });
        controller.onRepairStateChanged = [&saved](const AgentRepairState::State &state) {
            saved.append(state);
        };

        controller.noteTransaction(QStringLiteral("tx-1"));
        check(controller.repairState().transactionId == QStringLiteral("tx-1"),
              "R7：事务 id 由程序记住，不靠模型记忆");
        check(!saved.isEmpty(), "R7：状态变化会通知外层落盘");

        // 不是 `tx-…` 的 id 不收：事务字段只引用 `AgentRepairTransaction`。
        controller.noteTransaction(QStringLiteral("ws-1"));
        check(controller.repairState().transactionId == QStringLiteral("tx-1"),
              "R7：非 tx- 开头的 id 不进事务字段",
              controller.repairState().transactionId);

        // repair.finish 收尾之后不能再声称"还有活事务"。
        controller.invoke(callFor(QStringLiteral("repair.finish"),
                                  {{QStringLiteral("transactionId"), QStringLiteral("tx-1")}}));
        check(controller.repairState().transactionId.isEmpty(),
              "R7：事务收尾后清掉那个 id");

        // 里程碑：要求的没达到时 satisfied=false。
        controller.setRequiredMilestone(QStringLiteral("main_menu"));
        check(!controller.milestoneReached(),
              "R12：没达到验证目标时 satisfied=false");
        check(controller.verificationJson().value(QStringLiteral("satisfied")).toBool(false) ==
                  false,
              "R12：验证状态如实报");
    }
    // ---------------------------------------------------------------- R21：审批放行的结果也入账
    {
        FakeInnerEngine inner;
        inner.approvalTools = {QStringLiteral("repair.begin")};
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentCompositeToolEngine composite;
        composite.addEngine(&inner);
        composite.setWorkflow(&workflow);
        AgentExecutionController controller;
        controller.setEngine(&composite);
        controller.setWorkflow(&workflow);
        controller.beginIncident();

        // 假模型摆一份计划：repair.begin 拿工作区 → 引用它写文件 → 验证。
        QList<AgentPlanStep> steps;
        AgentPlanStep beginStep;
        beginStep.tool = QStringLiteral("repair.begin");
        beginStep.arguments =
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}};
        beginStep.reason = QStringLiteral("开事务");
        steps.append(beginStep);
        AgentPlanStep writeStep;
        writeStep.tool = QStringLiteral("fs.write");
        writeStep.arguments = QJsonObject{
            {QStringLiteral("path"), QStringLiteral("config/a.toml")},
            {QStringLiteral("content"), QStringLiteral("body")},
            {QStringLiteral("workspaceId"),
             QJsonObject{{QStringLiteral("$from"),
                          QStringLiteral("step:0.result.data.workspaceId")}}}};
        writeStep.reason = QStringLiteral("改配置");
        steps.append(writeStep);
        AgentPlanStep verifyStep;
        verifyStep.tool = QStringLiteral("logs.search");
        verifyStep.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}};
        verifyStep.reason = QStringLiteral("验证");
        verifyStep.verify = true;
        steps.append(verifyStep);
        QString planProblem;
        check(workflow.submitPlan(QStringLiteral("审批放行后继续"), steps, &planProblem),
              "R21 夹具：计划可提交", planProblem);
        workflow.approvePlan(true);

        // 计划覆盖第 1 步：复合层替用户点「允许」，结果照常入账（决定 2）。
        const AgentToolResult begun = controller.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}}));
        check(begun.status == AgentToolResult::Status::Ok,
              "R21：计划覆盖 repair.begin，直接执行成功", begun.summary);
        // 状态里只记事务 id：工作区不存副本，要用时向事务记录现查
        //（现查那一路由 AgentTaskStateTests 的 transactionWorkspace 用例钉住）。
        check(controller.repairState().transactionId == QStringLiteral("tx-1"),
              "R21：放行的事务也记进了处置状态",
              controller.repairState().transactionId);

        // 计划第 2 步引用第 1 步的 workspaceId：放行的结果不入账，这里必然失败。
        const AgentToolResult written = controller.invoke(callFor(
            QStringLiteral("fs.write"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("content"), QStringLiteral("body")}}));
        check(written.status == AgentToolResult::Status::Ok,
              "R21：放行的结果入账，下一步的 $from 解析成功", written.summary);
        check(inner.lastCall.arguments.value(QStringLiteral("workspaceId")).toString() ==
                  QStringLiteral("ws-1"),
              "R21：下一步真的拿到了上一步的 workspaceId",
              inner.lastCall.arguments.value(QStringLiteral("workspaceId")).toString());
    }

    // ---------------------------------------------------------------- 只读审批不放状态
    {
        FakeInnerEngine inner;
        inner.approvalTools = {QStringLiteral("mods.listVersions")};
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();

        const Agent::ToolCall query =
            callFor(QStringLiteral("mods.listVersions"),
                    QJsonObject{{QStringLiteral("projectId"), QStringLiteral("P1")}});
        const int epochBefore = controller.statusJson().value(QStringLiteral("epoch")).toInt();
        const AgentToolResult asked = controller.invoke(query);
        check(asked.status == AgentToolResult::Status::ApprovalRequired,
              "只读审批：平台查询先出审批卡", asked.summary);
        const AgentToolResult approved = controller.resolveApproval(
            asked.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(approved.status == AgentToolResult::Status::Ok, "只读审批：批准后照常返回结果",
              approved.summary);
        check(controller.statusJson().value(QStringLiteral("epoch")).toInt() == epochBefore,
              "只读审批：只读查询不动 epoch，去重缓存与预算保留");

        // 改状态的那一发照旧让 epoch 前进。
        inner.approvalTools = {QStringLiteral("repair.begin")};
        const AgentToolResult beginCard = controller.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}}));
        controller.resolveApproval(
            beginCard.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(controller.statusJson().value(QStringLiteral("epoch")).toInt() == epochBefore + 1,
              "只读审批：写类操作放行后才推进 epoch");
    }

    // ---------------------------------------------------------------- 分层验证：结论跟着里程碑走
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();
        controller.setRequiredMilestone(QStringLiteral("main_menu"));

        const AgentToolResult unverified = controller.invoke(callFor(
            QStringLiteral("workflow.finish"),
            QJsonObject{{QStringLiteral("report"), QStringLiteral("改完了")}}));
        check(unverified.status == AgentToolResult::Status::Ok,
              "分层验证：报告本身提交成功", unverified.summary);
        check(unverified.data.value(QStringLiteral("status")).toString() ==
                  QStringLiteral("fixed_unverified"),
              "分层验证：没打到验证目标，结论是 fixed_unverified",
              unverified.data.value(QStringLiteral("status")).toString());
        check(unverified.data.value(QStringLiteral("verification"))
                      .toObject()
                      .value(QStringLiteral("satisfied"))
                      .toBool(true) == false,
              "分层验证：报告带上验证状态");

        // 验证步打到目标的里程碑之后，同样的报告结论是 fixed。
        inner.milestone = QStringLiteral("main_menu");
        controller.invoke(callFor(QStringLiteral("repair.verify"),
                                  QJsonObject{{QStringLiteral("transactionId"),
                                               QStringLiteral("tx-1")}}));
        const AgentToolResult verified = controller.invoke(callFor(
            QStringLiteral("workflow.finish"),
            QJsonObject{{QStringLiteral("report"), QStringLiteral("改完了")}}));
        check(verified.data.value(QStringLiteral("status")).toString() == QStringLiteral("fixed"),
              "分层验证：达到目标后结论是 fixed",
              verified.data.value(QStringLiteral("status")).toString());
    }

    // ---------------------------------------------------------------- 证据复用也记步骤结果
    {
        FakeInnerEngine inner;
        inner.extraData = QJsonObject{{QStringLiteral("workspaceId"), QStringLiteral("ws-9")}};
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentCompositeToolEngine composite;
        composite.addEngine(&inner);
        composite.setWorkflow(&workflow);
        AgentExecutionController controller;
        controller.setEngine(&composite);
        controller.setWorkflow(&workflow);
        QString fingerprint = QStringLiteral("fp-1");
        AgentRepairState::State state;
        state.incidentId = QStringLiteral("incident-reuse");
        state.stage = QStringLiteral("collecting");
        controller.setRepairState(QStringLiteral("session-reuse"), state,
                                  [&fingerprint] { return fingerprint; });
        controller.beginIncident();

        // 先采一次，让证据落进处置状态。
        const Agent::ToolCall collect = callFor(QStringLiteral("loader.inspect"));
        check(controller.invoke(collect).status == AgentToolResult::Status::Ok,
              "证据复用夹具：第一次采集成功");
        controller.beginIncident();  // 新一轮：步骤结果清空，证据留着

        QList<AgentPlanStep> steps;
        AgentPlanStep inspectStep;
        inspectStep.tool = QStringLiteral("loader.inspect");
        inspectStep.reason = QStringLiteral("确认现场");
        steps.append(inspectStep);
        AgentPlanStep writeStep;
        writeStep.tool = QStringLiteral("fs.write");
        writeStep.arguments = QJsonObject{
            {QStringLiteral("path"), QStringLiteral("config/a.toml")},
            {QStringLiteral("content"), QStringLiteral("body")},
            {QStringLiteral("workspaceId"),
             QJsonObject{{QStringLiteral("$from"),
                          QStringLiteral("step:0.result.data.workspaceId")}}}};
        writeStep.reason = QStringLiteral("改配置");
        steps.append(writeStep);
        AgentPlanStep verifyStep;
        verifyStep.tool = QStringLiteral("logs.search");
        verifyStep.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}};
        verifyStep.reason = QStringLiteral("验证");
        verifyStep.verify = true;
        steps.append(verifyStep);
        QString problem;
        check(workflow.submitPlan(QStringLiteral("复用证据再写"), steps, &problem),
              "证据复用夹具：计划可提交", problem);
        workflow.approvePlan(true);

        // 现场没变 → 回短结果；这一步的结果照样要进步骤结果，$from 才取得到 data。
        const AgentToolResult reused = controller.invoke(collect);
        check(reused.data.value(QStringLiteral("reusedEvidence")).toBool(),
              "证据复用：第二次不重采", reused.summary);
        const AgentToolResult written = controller.invoke(callFor(
            QStringLiteral("fs.write"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("content"), QStringLiteral("body")}}));
        check(written.status == AgentToolResult::Status::Ok,
              "证据复用：复用的步骤也记了完整 data，$from 取得到", written.summary);
    }

    // ---------------------------------------------------------------- workflow.finish 里程碑保险与保守状态收口
    {
        auto runFinishCase = [](const QString &claimedStatus, bool reachMilestone,
                                bool blocked) -> AgentToolResult {
            FakeInnerEngine inner;
            inner.tools.removeAll(QStringLiteral("workflow.finish"));
            inner.tools.removeAll(QStringLiteral("workflow.submitPlan"));
            inner.tools.append(QStringLiteral("diagnostics.startup"));
            AgentWorkflow workflow;
            workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
            AgentWorkflowEngine wfEngine(&workflow);
            AgentCompositeToolEngine composite;
            composite.addEngine(&wfEngine);
            composite.addEngine(&inner);
            composite.setWorkflow(&workflow);

            AgentExecutionController controller;
            controller.setEngine(&composite);
            controller.setWorkflow(&workflow);
            controller.beginIncident();
            controller.setRequiredMilestone(QStringLiteral("main_menu"));

            // 先跑一条只读诊断工具，留下真实证据 E1（general 不强制必碰工具）。
            controller.invoke(callFor(QStringLiteral("diagnostics.startup")));
            if (blocked) {
                workflow.markBlocked(QStringLiteral("缺少能力"));
            }
            if (reachMilestone) {
                inner.milestone = QStringLiteral("main_menu");
                composite.setWorkflow(nullptr);
                controller.setWorkflow(nullptr);
                controller.invoke(callFor(QStringLiteral("repair.verify"),
                                          QJsonObject{{QStringLiteral("transactionId"),
                                                       QStringLiteral("tx-1")}}));
                composite.setWorkflow(&workflow);
                controller.setWorkflow(&workflow);
            }
            return controller.invoke(callFor(
                QStringLiteral("workflow.finish"),
                QJsonObject{{QStringLiteral("report"), QStringLiteral("修复总结")},
                            {QStringLiteral("unresolved"), QStringLiteral("无")},
                            {QStringLiteral("rootCause"), QStringLiteral("DUPLICATE_MOD")},
                            {QStringLiteral("status"), claimedStatus},
                            {QStringLiteral("evidenceIds"),
                             QJsonArray{QStringLiteral("E1"), QStringLiteral("E-GHOST")}}}));
        };

        const AgentToolResult unverifiedClaim = runFinishCase(QStringLiteral("fixed_verified"), false, false);
        check(unverifiedClaim.status == AgentToolResult::Status::Ok &&
                  unverifiedClaim.data.value(QStringLiteral("status")).toString() ==
                      QStringLiteral("fixed_unverified") &&
                  unverifiedClaim.data.value(QStringLiteral("claimedStatus")).toString() ==
                      QStringLiteral("fixed_verified") &&
                  unverifiedClaim.data.value(QStringLiteral("citedEvidenceIds")).toArray() ==
                      QJsonArray{QStringLiteral("E1")} &&
                  unverifiedClaim.data.value(QStringLiteral("unknownEvidenceIds")).toArray() ==
                      QJsonArray{QStringLiteral("E-GHOST")},
              "执行控制器：未打到里程碑时填 fixed_verified 被保险降为 fixed_unverified",
              unverifiedClaim.data.value(QStringLiteral("status")).toString() +
                  QStringLiteral(" / ") + unverifiedClaim.summary);

        const AgentToolResult mitigatedClaim = runFinishCase(QStringLiteral("mitigated"), false, false);
        check(mitigatedClaim.status == AgentToolResult::Status::Ok &&
                  mitigatedClaim.data.value(QStringLiteral("status")).toString() ==
                      QStringLiteral("mitigated") &&
                  mitigatedClaim.data.value(QStringLiteral("claimedStatus")).toString() ==
                      QStringLiteral("mitigated"),
              "执行控制器：填 mitigated 保留保守结论",
              mitigatedClaim.data.value(QStringLiteral("status")).toString() +
                  QStringLiteral(" / ") + mitigatedClaim.summary);

        const AgentToolResult blockedClaim = runFinishCase(QStringLiteral("fixed_verified"), false, true);
        check(blockedClaim.status == AgentToolResult::Status::Ok &&
                  blockedClaim.data.value(QStringLiteral("status")).toString() ==
                      QStringLiteral("needs_user") &&
                  blockedClaim.data.value(QStringLiteral("claimedStatus")).toString() ==
                      QStringLiteral("fixed_verified"),
              "执行控制器：受阻后填 fixed_verified 仍为 needs_user",
              blockedClaim.data.value(QStringLiteral("status")).toString() +
                  QStringLiteral(" / ") + blockedClaim.summary);

        const AgentToolResult verifiedClaim = runFinishCase(QStringLiteral("fixed_verified"), true, false);
        check(verifiedClaim.status == AgentToolResult::Status::Ok &&
                  verifiedClaim.data.value(QStringLiteral("status")).toString() ==
                      QStringLiteral("fixed") &&
                  verifiedClaim.data.value(QStringLiteral("claimedStatus")).toString() ==
                      QStringLiteral("fixed_verified"),
              "执行控制器：打到里程碑后填 fixed_verified 结论为 fixed",
              verifiedClaim.data.value(QStringLiteral("status")).toString() +
                  QStringLiteral(" / ") + verifiedClaim.summary);

        // 恢复自 m_repairState.evidence 的证据（m_workflow 里没有、也不依赖 requiredMilestone）：
        // finish 引用它时进 citedEvidenceIds，瞎编的进 unknownEvidenceIds。
        {
            FakeInnerEngine inner;
            inner.tools.removeAll(QStringLiteral("workflow.finish"));
            inner.tools.removeAll(QStringLiteral("workflow.submitPlan"));
            inner.tools.append(QStringLiteral("diagnostics.startup"));
            AgentWorkflow workflow;
            workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
            AgentWorkflowEngine wfEngine(&workflow);
            AgentCompositeToolEngine composite;
            composite.addEngine(&wfEngine);
            composite.addEngine(&inner);
            composite.setWorkflow(&workflow);

            AgentExecutionController controller;
            controller.setEngine(&composite);
            controller.setWorkflow(&workflow);
            AgentRepairState::State restored;
            restored.sessionId = QStringLiteral("session-resume-finish");
            restored.incidentId = QStringLiteral("incident-resume-finish");
            AgentRepairState::Evidence prior;
            prior.key = QStringLiteral("diagnostics.crashSnapshot\n{}");
            prior.tool = QStringLiteral("diagnostics.crashSnapshot");
            prior.evidenceIds = QStringList{QStringLiteral("E-RESUMED")};
            restored.evidence.insert(prior.key, prior);
            controller.setRepairState(restored.sessionId, restored,
                                      [] { return QStringLiteral("fp-resume"); });
            controller.beginIncident();

            // 留下一条真实证据 E1（只给 workflow 写入 E1，不含 E-RESUMED）。
            controller.invoke(callFor(QStringLiteral("diagnostics.startup")));
            check(!workflow.evidenceIds().contains(QStringLiteral("E-RESUMED")),
                  "执行控制器：续跑夹具中 m_workflow 不含上一轮恢复的证据");

            const AgentToolResult finished = controller.invoke(callFor(
                QStringLiteral("workflow.finish"),
                QJsonObject{{QStringLiteral("report"), QStringLiteral("结合上一轮证据给出结论")},
                            {QStringLiteral("evidenceIds"),
                             QJsonArray{QStringLiteral("E-RESUMED"), QStringLiteral("E-MADE-UP")}}}));
            const QJsonArray allIds = finished.data.value(QStringLiteral("evidenceIds")).toArray();
            const QJsonArray cited = finished.data.value(QStringLiteral("citedEvidenceIds")).toArray();
            const QJsonArray unknown = finished.data.value(QStringLiteral("unknownEvidenceIds")).toArray();
            check(finished.status == AgentToolResult::Status::Ok &&
                      allIds.contains(QStringLiteral("E-RESUMED")) &&
                      allIds.contains(QStringLiteral("E1")) &&
                      !allIds.contains(QStringLiteral("E-MADE-UP")) &&
                      cited.contains(QStringLiteral("E-RESUMED")) &&
                      !cited.contains(QStringLiteral("E-MADE-UP")) &&
                      unknown.contains(QStringLiteral("E-MADE-UP")) &&
                      !unknown.contains(QStringLiteral("E-RESUMED")),
                  "执行控制器：finish 对照全量已知证据（含 m_repairState）分流 cited 与 unknown",
                  finished.summary);
        }
    }

    // ---------------------------------------------------------------- workflow.reportBlocked 结构化参数与 wireName
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        controller.setWorkflow(&workflow);
        controller.beginIncident();

        // 先收集一条真实证据 E1，供后续核对 cited/unknown。
        controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));

        const AgentToolResult nonNeedsUser = controller.invoke(callFor(
            QStringLiteral("workflow_reportBlocked"),
            {{QStringLiteral("task"), QStringLiteral("upgrade_loader")},
             {QStringLiteral("reason"), QStringLiteral("missing_capability")},
             {QStringLiteral("detail"), QStringLiteral("无法升级加载器")},
             {QStringLiteral("status"), QStringLiteral("fixed_verified")}}));
        check(nonNeedsUser.status == AgentToolResult::Status::Error &&
                  controller.phase() != AgentExecutionController::Phase::Blocked,
              "执行控制器：reportBlocked status 只允许 needs_user，fixed_verified 被拒",
              nonNeedsUser.summary);

        const AgentToolResult badEvidence = controller.invoke(callFor(
            QStringLiteral("workflow_reportBlocked"),
            {{QStringLiteral("task"), QStringLiteral("upgrade_loader")},
             {QStringLiteral("reason"), QStringLiteral("missing_capability")},
             {QStringLiteral("detail"), QStringLiteral("无法升级加载器")},
             {QStringLiteral("evidenceIds"), QStringLiteral("E1")}}));
        check(badEvidence.status == AgentToolResult::Status::Error,
              "执行控制器：reportBlocked 非数组 evidenceIds 被拒", badEvidence.summary);

        const AgentToolResult badRootCause = controller.invoke(callFor(
            QStringLiteral("workflow_reportBlocked"),
            {{QStringLiteral("task"), QStringLiteral("upgrade_loader")},
             {QStringLiteral("reason"), QStringLiteral("missing_capability")},
             {QStringLiteral("detail"), QStringLiteral("无法升级加载器")},
             {QStringLiteral("rootCause"), 404}}));
        check(badRootCause.status == AgentToolResult::Status::Error,
              "执行控制器：reportBlocked 非字符串 rootCause 被拒", badRootCause.summary);

        const QJsonArray passedIds{QStringLiteral("E1"), QStringLiteral("E-UNKNOWN")};
        const AgentToolResult ok = controller.invoke(callFor(
            QStringLiteral("workflow_reportBlocked"),
            {{QStringLiteral("task"), QStringLiteral("upgrade_loader")},
             {QStringLiteral("reason"), QStringLiteral("missing_capability")},
             {QStringLiteral("requiredCapability"), QStringLiteral("loader.install")},
             {QStringLiteral("detail"), QStringLiteral("需要 Loader >= 0.20.1")},
             {QStringLiteral("rootCause"), QStringLiteral("LOADER_VERSION_TOO_OLD")},
             {QStringLiteral("status"), QStringLiteral("needs_user")},
             {QStringLiteral("evidenceIds"), passedIds}}));
        check(ok.status == AgentToolResult::Status::Ok &&
                  controller.phase() == AgentExecutionController::Phase::Blocked &&
                  ok.data.value(QStringLiteral("rootCause")).toString() ==
                      QStringLiteral("LOADER_VERSION_TOO_OLD") &&
                  ok.data.value(QStringLiteral("status")).toString() == QStringLiteral("needs_user") &&
                  ok.data.value(QStringLiteral("evidenceIds")).toArray() ==
                      QJsonArray{QStringLiteral("E1")} &&
                  ok.data.value(QStringLiteral("citedEvidenceIds")).toArray() ==
                      QJsonArray{QStringLiteral("E1")} &&
                  ok.data.value(QStringLiteral("unknownEvidenceIds")).toArray() ==
                      QJsonArray{QStringLiteral("E-UNKNOWN")} &&
                  !controller.statusJson()
                       .value(QStringLiteral("evidenceIds"))
                       .toArray()
                       .contains(QStringLiteral("E-UNKNOWN")) &&
                  controller.blockedReport().value(QStringLiteral("rootCause")).toString() ==
                      QStringLiteral("LOADER_VERSION_TOO_OLD"),
              "执行控制器：reportBlocked 支持 wireName 并核对证据分流 cited/unknown",
              ok.summary);
    }

    // ---------------------------------------------------------------- #209 B2-2：计划快照落进任务状态
    {
        FakeInnerEngine inner;
        inner.tools.removeAll(QStringLiteral("workflow.submitPlan"));
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentWorkflowEngine wfEngine(&workflow);
        AgentCompositeToolEngine composite;
        composite.addEngine(&wfEngine);
        composite.addEngine(&inner);
        composite.setWorkflow(&workflow);
        AgentExecutionController controller;
        controller.setEngine(&composite);
        controller.setWorkflow(&workflow);
        controller.beginIncident();
        int saves = 0;
        controller.onRepairStateChanged = [&saves](const AgentRepairState::State &) { ++saves; };

        // 写步的参数里带一段原文：落盘只许出现哈希，不许出现它。
        const QString secret = QStringLiteral("SECRET-CONTENT-9f3a");
        const QJsonObject writeStep{
            {QStringLiteral("tool"), QStringLiteral("fs.write")},
            {QStringLiteral("arguments"),
             QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                         {QStringLiteral("content"), secret},
                         {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}},
            {QStringLiteral("reason"), QStringLiteral("改配置")}};
        const QJsonObject verifyStep{
            {QStringLiteral("tool"), QStringLiteral("logs.search")},
            {QStringLiteral("arguments"),
             QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}}},
            {QStringLiteral("reason"), QStringLiteral("验证")},
            {QStringLiteral("verify"), true}};
        const AgentToolResult asked = controller.invoke(callFor(
            QStringLiteral("workflow.submitPlan"),
            QJsonObject{{QStringLiteral("goal"), QStringLiteral("修好启动崩溃")},
                        {QStringLiteral("steps"), QJsonArray{writeStep, verifyStep}}}));
        check(asked.status == AgentToolResult::Status::ApprovalRequired,
              "计划快照：计划提交之后挂起等批准", asked.summary);
        const AgentRepairState::PlanRecord pending = controller.repairState().plan;
        check(!pending.isEmpty() && !pending.approved &&
                  pending.workflowStage == QStringLiteral("await-plan-approval") &&
                  pending.steps.size() == 2 && !pending.sha256.isEmpty(),
              "计划快照：待批时记下哈希、步数与阶段",
              pending.workflowStage + QStringLiteral(" / ") + pending.sha256);
        check(pending.steps.at(0).tool == QStringLiteral("fs.write") &&
                  !pending.steps.at(0).verify && pending.steps.at(1).verify &&
                  !pending.steps.at(0).argumentsSha256.isEmpty(),
              "计划快照：每一步只记工具、验证标记与参数哈希");
        check(!QString::fromUtf8(QJsonDocument(controller.repairState().toJson())
                                    .toJson(QJsonDocument::Compact))
                   .contains(secret),
              "计划快照：参数不落原文");

        // 批准。
        const int savesBeforeApprove = saves;
        const AgentToolResult approved = controller.resolveApproval(
            asked.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(approved.status == AgentToolResult::Status::Ok,
              "计划快照：批准照旧放行", approved.summary);
        const AgentRepairState::PlanRecord afterApprove = controller.repairState().plan;
        check(afterApprove.approved && !afterApprove.approvedAt.isEmpty() &&
                  afterApprove.workflowStage == QStringLiteral("execute"),
              "计划快照：批准后记下批准时间与阶段",
              afterApprove.workflowStage + QStringLiteral(" / ") + afterApprove.approvedAt);
        check(saves > savesBeforeApprove, "计划快照：批准让状态落盘一次",
              QString::number(saves));

        // 重启读回那一份（批准状态不跨重启）：盘上留的是上次的批准时间，读回来只作记录。
        const QString staleApprovedAt = QStringLiteral("2026-12-02T08:10:00Z");
        AgentRepairState::State restored = controller.repairState();
        restored.plan.approvedAt = staleApprovedAt;
        controller.setRepairState(restored.sessionId, restored, [] { return QString(); });
        // 重启之后去重缓存是空的：不清掉的话，同样的提交会拿缓存里的上一次结果答复。
        controller.noteStateChange(QStringLiteral("restart"));
        check(!controller.repairState().plan.approved &&
                  controller.repairState().plan.approvedAt == staleApprovedAt,
              "计划快照：读回的那份只留批准时间，不算已批准",
              controller.repairState().plan.approvedAt);

        workflow.reset();  // 重启之后工作流里没有计划，要靠模型重新提交
        const QJsonObject resubmittedPlan{
            {QStringLiteral("goal"), QStringLiteral("修好启动崩溃")},
            {QStringLiteral("steps"), QJsonArray{writeStep, verifyStep}}};
        const AgentToolResult resubmitted =
            controller.invoke(callFor(QStringLiteral("workflow.submitPlan"), resubmittedPlan));
        check(resubmitted.status == AgentToolResult::Status::ApprovalRequired,
              "计划快照：重启之后重新提交同一份计划照样要批准", resubmitted.summary);
        const AgentToolResult reApproved = controller.resolveApproval(
            resubmitted.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(reApproved.status == AgentToolResult::Status::Ok,
              "计划快照：重新批准照旧放行", reApproved.summary);
        const AgentRepairState::PlanRecord reApprovedPlan = controller.repairState().plan;
        check(reApprovedPlan.approved && !reApprovedPlan.approvedAt.isEmpty() &&
                  reApprovedPlan.approvedAt != staleApprovedAt,
              "计划快照：重新批准记这一次的时间，不沿用读回的那份",
              reApprovedPlan.approvedAt);

        // 同一进程里重读任务状态、工作流那份计划却还是批准状态：再提交同一份计划直接复用放行，
        // 快照跟着变回已批准。这条路上旧代码会把盘上那个时间原样带回来，所以批准时间也得换。
        const QString staleAgain = QStringLiteral("2026-12-01T07:00:00Z");
        AgentRepairState::State reloaded = controller.repairState();
        reloaded.plan.approvedAt = staleAgain;
        controller.setRepairState(reloaded.sessionId, reloaded, [] { return QString(); });
        controller.noteStateChange(QStringLiteral("reload"));
        const AgentToolResult reused = controller.invoke(
            callFor(QStringLiteral("workflow.submitPlan"), resubmittedPlan));
        check(reused.status == AgentToolResult::Status::Ok &&
                  reused.data.value(QStringLiteral("reusedRepeat")).toBool(),
              "计划快照：同一份计划复用放行", reused.summary);
        const AgentRepairState::PlanRecord reusedPlan = controller.repairState().plan;
        check(reusedPlan.approved && !reusedPlan.approvedAt.isEmpty() &&
                  reusedPlan.approvedAt != staleAgain,
              "计划快照：复用已批准的计划也记这一次的批准时间", reusedPlan.approvedAt);

        // 执行第 1 步。
        const AgentToolResult written = controller.invoke(callFor(
            QStringLiteral("fs.write"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("content"), secret},
                        {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));
        check(written.status == AgentToolResult::Status::Ok,
              "计划快照：批准后的写步能执行", written.summary);
        check(controller.repairState().plan.executedSteps == 1,
              "计划快照：执行一步之后步数跟着走",
              QString::number(controller.repairState().plan.executedSteps));

        // 换一份计划再拒绝：计划作废、快照清空。
        const QJsonObject disableStep{
            {QStringLiteral("tool"), QStringLiteral("mods.setEnabled")},
            {QStringLiteral("arguments"),
             QJsonObject{{QStringLiteral("fileName"), QStringLiteral("x.jar")},
                         {QStringLiteral("enabled"), false}}},
            {QStringLiteral("reason"), QStringLiteral("停用冲突模组")}};
        const AgentToolResult second = controller.invoke(callFor(
            QStringLiteral("workflow.submitPlan"),
            QJsonObject{{QStringLiteral("goal"), QStringLiteral("换一份计划")},
                        {QStringLiteral("steps"), QJsonArray{disableStep, verifyStep}}}));
        check(second.status == AgentToolResult::Status::ApprovalRequired,
              "计划快照：新计划重新待批", second.summary);
        const AgentRepairState::PlanRecord secondPending = controller.repairState().plan;
        check(secondPending.sha256 != pending.sha256 && secondPending.approvedAt.isEmpty(),
              "计划快照：换了计划之后哈希与批准时间都跟着换",
              secondPending.sha256);
        controller.resolveApproval(
            second.approval.value(QStringLiteral("approvalId")).toString(), false);
        check(controller.repairState().plan.isEmpty(), "计划快照：拒绝之后计划清空",
              controller.repairState().plan.sha256);
    }

    // ---------------------------------------------------------------- #209 B2-2：重启读回的计划不算已批准
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        controller.setWorkflow(&workflow);

        AgentRepairState::State restored = AgentRepairState::fresh(
            QStringLiteral("session-plan-restore"), QStringLiteral("inst-1"),
            QStringLiteral("crash-rescue"));
        restored.plan.sha256 = QStringLiteral("plan-sha-restored");
        restored.plan.goal = QStringLiteral("停用冲突模组再验证");
        restored.plan.approved = true;
        restored.plan.approvedAt = QStringLiteral("2026-12-02T08:10:00Z");
        restored.plan.executedSteps = 1;
        restored.plan.workflowStage = QStringLiteral("execute");
        AgentRepairState::PlanStepRecord step;
        step.tool = QStringLiteral("mods.setEnabled");
        step.argumentsSha256 = QStringLiteral("sha-restored");
        restored.plan.steps = {step};
        controller.setRepairState(restored.sessionId, restored, [] { return QString(); });

        check(!controller.repairState().plan.approved &&
                  controller.repairState().plan.workflowStage == QStringLiteral("restored"),
              "计划快照：重启读回的计划不算已批准",
              controller.repairState().plan.workflowStage);

        // 读回之后跑一个只读工具：工作流里没有计划，但这份记录不许被抹掉。
        controller.invoke(callFor(QStringLiteral("logs.search"),
                                  {{QStringLiteral("query"), QStringLiteral("ERROR")}}));
        const AgentRepairState::PlanRecord kept = controller.repairState().plan;
        check(kept.sha256 == QStringLiteral("plan-sha-restored") && kept.steps.size() == 1,
              "计划快照：重启读回的计划不被只读工具抹掉", kept.sha256);
    }

    // ---------------------------------------------------------------- #280 C1-3 P6：重启读回恢复阶段
    {
        QTemporaryDir sandbox;
        AgentRepairState::Store store(sandbox.path());
        const QString sessionId = QStringLiteral("session-c13-p6");
        AgentRepairState::State saved = AgentRepairState::fresh(
            sessionId, QStringLiteral("inst-p6"), QStringLiteral("crash-rescue"),
            QString::fromLatin1(AgentRepairState::Reason::kNewCrash));
        saved.stage = QStringLiteral("verifying");
        check(store.save(sessionId, saved), "C1-3 P6：先落一份 stage=verifying 的 state.json");

        AgentRepairState::State loaded;
        check(store.load(sessionId, &loaded), "C1-3 P6：读回 state.json");
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.onRepairStateChanged = [&](const AgentRepairState::State &updated) {
            store.save(sessionId, updated);
        };
        controller.setRepairState(sessionId, loaded, [] { return QString(); });
        check(controller.phaseName() == QStringLiteral("verifying"),
              "C1-3 P6：setRepairState 后 phaseName 恢复成 verifying", controller.phaseName());

        controller.invoke(callFor(QStringLiteral("logs.search"),
                                  {{QStringLiteral("query"), QStringLiteral("INFO")}}));
        AgentRepairState::State afterRead;
        check(store.load(sessionId, &afterRead) &&
                  controller.phaseName() == QStringLiteral("verifying") &&
                  afterRead.stage == QStringLiteral("verifying"),
              "C1-3 P6：调只读工具之后盘上 stage 仍是 verifying", afterRead.stage);

        // 无法映射的阶段回退 collecting。
        loaded.stage = QStringLiteral("unknown_stage");
        controller.setRepairState(sessionId, loaded, [] { return QString(); });
        check(controller.phaseName() == QStringLiteral("collecting"),
              "C1-3 P6：未知阶段回退 collecting", controller.phaseName());
    }

    // ---------------------------------------------------------------- #280 C1-3：会话内进急救 / 工作区崩溃不算 / crashKey 补写 / 新崩溃
    {
        FakeInnerEngine inner;
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.setWorkflow(&workflow);

        AgentRepairState::State state = AgentRepairState::fresh(
            QStringLiteral("session-c13-crash"), QStringLiteral("inst-1"),
            QStringLiteral("general"),
            QString::fromLatin1(AgentRepairState::Reason::kNewSession));
        state.incidentStartedAt = QStringLiteral("2026-12-03T10:00:00Z");
        controller.setRepairState(state.sessionId, state, [] { return QString(); });

        // 先在 general 会话里采一条证据并批准一份计划。
        controller.invoke(callFor(QStringLiteral("logs.search"),
                                  {{QStringLiteral("query"), QStringLiteral("WARN")}}));
        AgentPlanStep step;
        step.tool = QStringLiteral("repair.begin");
        step.arguments = QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
        step.reason = QStringLiteral("准备修复");
        AgentPlanStep verifyStep;
        verifyStep.tool = QStringLiteral("logs.search");
        verifyStep.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("OK")}};
        verifyStep.reason = QStringLiteral("验证");
        verifyStep.verify = true;
        QString planProblem;
        check(workflow.submitPlan(QStringLiteral("排查前计划"), {step, verifyStep}, &planProblem),
              "C1-3：general 会话先建计划", planProblem);
        workflow.approvePlan(true);
        const QString originalIncidentId = controller.repairState().incidentId;
        const QStringList evidenceBefore = controller.evidenceIds();

        QList<QPair<QString, bool>> detected;
        controller.onCrashDetected = [&](const QString &key, bool isNew) {
            detected.append({key, isNew});
        };

        // 1) 工作区测试崩溃不算：repair.verify / instance.testLaunch / mods.bisect 不写 crashKey。
        inner.extraData = QJsonObject{{QStringLiteral("crashDetected"), true},
                                      {QStringLiteral("instanceId"), QStringLiteral("inst-1")},
                                      {QStringLiteral("reportId"), QStringLiteral("crash-ws.txt")}};
        controller.invoke(callFor(QStringLiteral("repair.verify"),
                                  {{QStringLiteral("transactionId"), QStringLiteral("tx-1")}}));
        controller.invoke(callFor(QStringLiteral("instance.testLaunch"),
                                  {{QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));
        controller.invoke(callFor(QStringLiteral("mods.bisect"),
                                  {{QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));
        check(controller.repairState().crashKey.isEmpty() && detected.isEmpty(),
              "C1-3：工作区里的测试启动/验证崩溃不写 crashKey",
              controller.repairState().crashKey);

        // 2) general 会话里 crashSnapshot 发现真实崩溃：写入 crashKey，incidentId 不变，
        //    计划和证据都保留；crash-rescue / repair-plan 附在这条工具结果上（#317 E3）。
        inner.extraData = QJsonObject{
            {QStringLiteral("crashDetected"), true},
            {QStringLiteral("instanceId"), QStringLiteral("inst-1")},
            {QStringLiteral("source"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("crash-report")},
                         {QStringLiteral("reportId"), QStringLiteral("crash-first.txt")},
                         {QStringLiteral("modifiedAt"), QStringLiteral("2026-12-03T09:59:50Z")}}}};
        const AgentToolResult firstSnap =
            controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(firstSnap.status == AgentToolResult::Status::Ok &&
                  !firstSnap.data.value(QStringLiteral("newCrash")).toBool(),
              "C1-3：首次发现崩溃不标 newCrash");
        const AgentRepairState::State afterFirst = controller.repairState();
        check(afterFirst.crashKey == QStringLiteral("inst-1|crash-first.txt") &&
                  afterFirst.skill == QStringLiteral("general") &&
                  workflow.skill().id == QStringLiteral("general") &&
                  afterFirst.incidentId == originalIncidentId && workflow.planApproved() &&
                  workflow.planSteps().size() == 2 &&
                  controller.evidenceIds().contains(evidenceBefore.constFirst()),
              "C1-3：首次发现崩溃 → 写 crashKey、系统提示不换、incidentId 不变、计划与证据保留",
              afterFirst.crashKey + QLatin1Char('/') + afterFirst.skill);
        check(firstSnap.attachedSkills.contains(QStringLiteral("Attached skill: crash-rescue")) &&
                  firstSnap.attachedSkills.contains(QStringLiteral("Attached skill: repair-plan")) &&
                  afterFirst.loadedSkills.contains(QStringLiteral("crash-rescue")) &&
                  afterFirst.loadedSkills.contains(QStringLiteral("repair-plan")),
              "C1-3：首次发现崩溃后那条工具结果带上 crash-rescue + repair-plan",
              firstSnap.attachedSkills.left(80));
        check(detected.size() == 1 && detected.first().first == QStringLiteral("inst-1|crash-first.txt") &&
                  !detected.first().second,
              "C1-3：首次发现崩溃触发 onCrashDetected(isNew=false)");

        // 3) 不同且更晚的崩溃：标 newCrash=true，但本回合内不重置 incidentId / crashKey。
        AgentExecutionController::Limits generous = AgentExecutionController::Limits::defaults();
        generous.perTool.insert(QStringLiteral("diagnostics.crashSnapshot"), 5);
        controller.setLimits(generous);
        controller.noteStateChange(QStringLiteral("after-first"));
        inner.extraData = QJsonObject{
            {QStringLiteral("crashDetected"), true},
            {QStringLiteral("instanceId"), QStringLiteral("inst-1")},
            {QStringLiteral("source"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("crash-report")},
                         {QStringLiteral("reportId"), QStringLiteral("crash-later.txt")},
                         {QStringLiteral("modifiedAt"), QStringLiteral("2026-12-03T10:05:00Z")}}}};
        const AgentToolResult laterSnap =
            controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(laterSnap.status == AgentToolResult::Status::Ok &&
                  laterSnap.data.value(QStringLiteral("newCrash")).toBool(),
              "C1-3：更晚的新崩溃在结果里标 newCrash=true");
        check(controller.repairState().incidentId == originalIncidentId &&
                  controller.repairState().crashKey == QStringLiteral("inst-1|crash-first.txt"),
              "C1-3：新崩溃在调用期不重置 incidentId 与 crashKey");
        check(detected.size() == 2 &&
                  detected.last().first == QStringLiteral("inst-1|crash-later.txt") &&
                  detected.last().second,
              "C1-3：更晚的新崩溃触发 onCrashDetected(isNew=true)");

        // 4) crashKey 补写：exit@ 会话在 crashSnapshot 返回同一崩溃的报告文件名后改成报告形式。
        AgentRepairState::State exitState = AgentRepairState::fresh(
            QStringLiteral("session-c13-backfill"), QStringLiteral("inst-1"),
            QStringLiteral("crash-rescue"),
            QString::fromLatin1(AgentRepairState::Reason::kNewCrash));
        exitState.incidentStartedAt = QStringLiteral("2026-12-03T10:00:05Z");
        exitState.crashKey = AgentCrashSnapshot::crashKey(
            QStringLiteral("inst-1"), QString(),
            QDateTime::fromString(QStringLiteral("2026-12-03T10:00:00Z"), Qt::ISODate));
        controller.setRepairState(exitState.sessionId, exitState, [] { return QString(); });
        controller.noteStateChange(QStringLiteral("backfill"));
        detected.clear();
        inner.extraData = QJsonObject{
            {QStringLiteral("crashDetected"), true},
            {QStringLiteral("instanceId"), QStringLiteral("inst-1")},
            {QStringLiteral("source"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("crash-report")},
                         {QStringLiteral("reportId"), QStringLiteral("crash-same.txt")},
                         {QStringLiteral("modifiedAt"), QStringLiteral("2026-12-03T10:00:00Z")}}}};
        const AgentToolResult backfillRes =
            controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(backfillRes.status == AgentToolResult::Status::Ok &&
                  !backfillRes.data.value(QStringLiteral("newCrash")).toBool() &&
                  controller.repairState().crashKey == QStringLiteral("inst-1|crash-same.txt") &&
                  detected.isEmpty(),
              "C1-3：exit@ crashKey 在拿到同一崩溃报告文件名后补写成报告形式",
              controller.repairState().crashKey);
    }

    // ---------------------------------------------------------------- #280 C1-3：workflow.startNewIncident 延迟重置
    {
        FakeInnerEngine inner;
        inner.tools.removeAll(QStringLiteral("workflow.startNewIncident"));
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentWorkflowEngine wfEngine(&workflow);
        AgentCompositeToolEngine composite;
        composite.addEngine(&inner);
        composite.addEngine(&wfEngine);
        composite.setWorkflow(&workflow);

        AgentExecutionController controller;
        controller.setEngine(&composite);
        controller.setWorkflow(&workflow);
        AgentRepairState::State initial = AgentRepairState::fresh(
            QStringLiteral("session-c13-newprob"), QStringLiteral("inst-1"),
            QStringLiteral("crash-rescue"),
            QString::fromLatin1(AgentRepairState::Reason::kNewCrash));
        controller.setRepairState(initial.sessionId, initial, [] { return QString(); });

        AgentPlanStep beginStep;
        beginStep.tool = QStringLiteral("repair.begin");
        beginStep.arguments = QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
        beginStep.reason = QStringLiteral("开事务");
        AgentPlanStep s;
        s.tool = QStringLiteral("logs.search");
        s.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("ERR")}};
        s.reason = QStringLiteral("查日志");
        s.verify = true;
        QString planProblem;
        check(workflow.submitPlan(QStringLiteral("旧计划"), {beginStep, s}, &planProblem),
              "C1-3 startNewIncident：先建旧计划", planProblem);
        workflow.approvePlan(true);
        const QString beforeId = controller.repairState().incidentId;

        const AgentToolResult started = controller.invoke(callFor(
            QStringLiteral("workflow.startNewIncident"),
            QJsonObject{{QStringLiteral("summary"), QStringLiteral("排查光影卡顿")}}));
        check(started.status == AgentToolResult::Status::Ok &&
                  started.summary == QStringLiteral("已开始新的处置：排查光影卡顿"),
              "C1-3 startNewIncident：无需审批卡，返回定稿 summary", started.summary);
        // 重点 1：调用执行期间不立刻重置，等下一次调用前才重置。
        check(controller.repairState().incidentId == beforeId,
              "C1-3 startNewIncident：调用期未立即 beginIncident");

        const AgentToolResult nextCall = controller.invoke(callFor(
            QStringLiteral("logs.search"), {{QStringLiteral("query"), QStringLiteral("shader")}}));
        check(nextCall.status == AgentToolResult::Status::Ok &&
                  controller.repairState().incidentId != beforeId &&
                  controller.repairState().incidentReason ==
                      QString::fromLatin1(AgentRepairState::Reason::kUserNewProblem) &&
                  workflow.planSteps().isEmpty() && !workflow.planApproved(),
              "C1-3 startNewIncident：下一次工具调用看到新 incidentId、原因 user_new_problem、计划清空",
              controller.repairState().incidentId + QLatin1Char('/') +
                  controller.repairState().incidentReason);
    }

    // ---------------------------------------------------------------- #280 C1-3 R1：看更早报告不算新崩溃
    {
        FakeInnerEngine inner;
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.setWorkflow(&workflow);
        AgentExecutionController::Limits generous = AgentExecutionController::Limits::defaults();
        generous.perTool.insert(QStringLiteral("diagnostics.crashSnapshot"), 5);
        controller.setLimits(generous);

        AgentRepairState::State state = AgentRepairState::fresh(
            QStringLiteral("session-c13-r1"), QStringLiteral("inst-1"), QStringLiteral("general"),
            QString::fromLatin1(AgentRepairState::Reason::kNewSession));
        state.incidentStartedAt = QStringLiteral("2026-12-03T10:00:00Z");
        controller.setRepairState(state.sessionId, state, [] { return QString(); });

        QList<QPair<QString, bool>> detected;
        controller.onCrashDetected = [&](const QString &key, bool isNew) {
            detected.append({key, isNew});
        };

        // 先发现较晚的崩溃 B（10:05），再按 reportId 回看更早的报告 A（10:02，虽晚于 10:00 但早于 B）。
        inner.extraData = QJsonObject{
            {QStringLiteral("crashDetected"), true},
            {QStringLiteral("instanceId"), QStringLiteral("inst-1")},
            {QStringLiteral("source"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("crash-report")},
                         {QStringLiteral("reportId"), QStringLiteral("crash-B.txt")},
                         {QStringLiteral("modifiedAt"), QStringLiteral("2026-12-03T10:05:00Z")}}}};
        controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(controller.repairState().crashKey == QStringLiteral("inst-1|crash-B.txt") &&
                  controller.repairState().crashAt == QStringLiteral("2026-12-03T10:05:00Z"),
              "C1-3 R1：首次崩溃记下 crashKey 与 crashAt",
              controller.repairState().crashKey + QLatin1Char('@') +
                  controller.repairState().crashAt);

        detected.clear();
        inner.extraData = QJsonObject{
            {QStringLiteral("crashDetected"), true},
            {QStringLiteral("instanceId"), QStringLiteral("inst-1")},
            {QStringLiteral("source"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("crash-report")},
                         {QStringLiteral("reportId"), QStringLiteral("crash-A.txt")},
                         {QStringLiteral("modifiedAt"), QStringLiteral("2026-12-03T10:02:00Z")}}}};
        const AgentToolResult earlier = controller.invoke(callFor(
            QStringLiteral("diagnostics.crashSnapshot"),
            QJsonObject{{QStringLiteral("reportId"), QStringLiteral("crash-A.txt")}}));
        check(earlier.status == AgentToolResult::Status::Ok &&
                  !earlier.data.value(QStringLiteral("newCrash")).toBool() &&
                  controller.repairState().crashKey == QStringLiteral("inst-1|crash-B.txt") &&
                  detected.isEmpty(),
              "C1-3 R1：回看早于当前崩溃时间的报告不标 newCrash、crashKey 不变",
              controller.repairState().crashKey);

        // 真正晚于 B 的崩溃 C（10:08）仍标 newCrash=true。
        inner.extraData = QJsonObject{
            {QStringLiteral("crashDetected"), true},
            {QStringLiteral("instanceId"), QStringLiteral("inst-1")},
            {QStringLiteral("source"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("crash-report")},
                         {QStringLiteral("reportId"), QStringLiteral("crash-C.txt")},
                         {QStringLiteral("modifiedAt"), QStringLiteral("2026-12-03T10:08:00Z")}}}};
        const AgentToolResult newer = controller.invoke(callFor(
            QStringLiteral("diagnostics.crashSnapshot"),
            QJsonObject{{QStringLiteral("reportId"), QStringLiteral("crash-C.txt")}}));
        check(newer.data.value(QStringLiteral("newCrash")).toBool() &&
                  detected.size() == 1 && detected.first().second,
              "C1-3 R1：同时晚于处置开始与当前崩溃的报告才标 newCrash");
    }

    // ---------------------------------------------------------------- #280 C1-3 R3：正常退出的日志不算崩溃
    {
        QTemporaryDir sandbox;
        const QString logPath = sandbox.filePath(QStringLiteral("latest.log"));
        {
            QFile logFile(logPath);
            if (logFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                logFile.write("[10:00:00] [main/ERROR]: Non-fatal plugin warning\n"
                              "java.lang.NullPointerException: harmless client tick\n"
                              "\tat com.example.Mod.tick(Mod.java:10)\n");
                logFile.close();
            }
        }
        class NoReportsHost final : public AgentLauncherTestHost {
        public:
            bool crashReports(const QString &, QList<AgentHostCrashReport> *items,
                              QString *) override {
                items->clear();
                return true;
            }
        } host;
        host.logPath = logPath;
        host.exitFacts.exitCode = 0;
        host.exitFacts.crashed = false;
        AgentDiagnosticProjection::InstanceFacts inst;
        inst.instanceId = QStringLiteral("inst-r3");
        inst.instanceName = QStringLiteral("R3 Normal Exit");
        host.instances = {inst};

        AgentToolContext ctx;
        ctx.sessionId = QStringLiteral("session-c13-r3");
        ctx.instanceId = inst.instanceId;
        ctx.instanceName = inst.instanceName;
        ctx.rootPath = sandbox.path();
        AgentLauncherTools launcher(&host, [ctx](QString *) { return ctx; });
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentCompositeToolEngine composite;
        composite.addEngine(&launcher);
        composite.setWorkflow(&workflow);

        AgentExecutionController controller;
        controller.setEngine(&composite);
        controller.setWorkflow(&workflow);
        controller.setRepairState(
            ctx.sessionId,
            AgentRepairState::fresh(ctx.sessionId, inst.instanceId, QStringLiteral("general"),
                                    QString::fromLatin1(AgentRepairState::Reason::kNewSession)),
            [] { return QString(); });
        bool notified = false;
        controller.onCrashDetected = [&](const QString &, bool) { notified = true; };

        const AgentToolResult normalSnap =
            controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(normalSnap.status == AgentToolResult::Status::Ok &&
                  !normalSnap.data.value(QStringLiteral("crashDetected")).toBool() &&
                  workflow.skill().id == QStringLiteral("general") &&
                  controller.repairState().skill == QStringLiteral("general") &&
                  controller.repairState().crashKey.isEmpty() && !notified,
              "C1-3 R3：正常退出且日志含异常 → general 不切急救、不写 crashKey、无通知",
              workflow.skill().id + QLatin1Char('/') + controller.repairState().crashKey);

        // 上一次启动确实异常退出时，同样读游戏日志才切进急救。
        host.exitFacts.crashed = true;
        AgentExecutionController::Limits generous = AgentExecutionController::Limits::defaults();
        generous.perTool.insert(QStringLiteral("diagnostics.crashSnapshot"), 5);
        controller.setLimits(generous);
        controller.noteStateChange(QStringLiteral("after-crash"));
        const AgentToolResult crashSnap =
            controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(crashSnap.status == AgentToolResult::Status::Ok &&
                  crashSnap.data.value(QStringLiteral("crashDetected")).toBool() &&
                  workflow.skill().id == QStringLiteral("general") &&
                  crashSnap.attachedSkills.contains(QStringLiteral("Attached skill: crash-rescue")) &&
                  !controller.repairState().crashKey.isEmpty() && notified,
              "C1-3 R3：异常退出后读游戏日志才写 crashKey 并附崩溃手册",
              controller.repairState().crashKey);
    }

    // ---------------------------------------------------------------- #280 C1-3 R4：现场指纹变化跳过同 epoch 去重缓存
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        QString fp = QStringLiteral("fp-v1");
        const AgentRepairState::State state = AgentRepairState::fresh(
            QStringLiteral("session-c13-r4"), QStringLiteral("inst-1"), QStringLiteral("general"),
            QString::fromLatin1(AgentRepairState::Reason::kNewSession));
        controller.setRepairState(state.sessionId, state, [&] { return fp; });

        const Agent::ToolCall call = callFor(QStringLiteral("instance.context"));
        const AgentToolResult first = controller.invoke(call);
        check(first.status == AgentToolResult::Status::Ok && inner.invokes == 1,
              "C1-3 R4：采集工具首次真执行");
        fp = QStringLiteral("fp-v2");
        const AgentToolResult second = controller.invoke(call);
        check(second.status == AgentToolResult::Status::Ok && inner.invokes == 2 &&
                  !second.data.value(QStringLiteral("reusedRepeat")).toBool() &&
                  !second.data.value(QStringLiteral("reusedEvidence")).toBool(),
              "C1-3 R4：现场指纹变更后同签名采集工具跳过旧缓存真执行",
              QString::number(inner.invokes));
    }

    // ---------------------------------------------------------------- #299 / #300：写入流水、认领记录与封口签名
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        const AgentRepairState::State state = AgentRepairState::fresh(
            QStringLiteral("session-writes"), QStringLiteral("inst-1"),
            QStringLiteral("crash-rescue"),
            QString::fromLatin1(AgentRepairState::Reason::kNewSession));
        controller.setRepairState(state.sessionId, state, [] { return QString(); });
        int saves = 0;
        controller.onRepairStateChanged = [&saves](const AgentRepairState::State &) { ++saves; };

        // 直写原实例：结果里带 files 与撤销备份 id，没有事务也没有工作区。
        inner.extraData = QJsonObject{
            {QStringLiteral("files"),
             QJsonArray{QStringLiteral("mods/sodium-fabric-0.9.2+mc26.2.jar")}},
            {QStringLiteral("backupId"), QStringLiteral("backup-res-1")}};
        controller.invoke(callFor(QStringLiteral("resources.install"),
                                  {{QStringLiteral("kind"), QStringLiteral("mod")},
                                   {QStringLiteral("projectId"), QStringLiteral("sodium")}}));
        // 事务里的一步：结果带事务与工作区，路径在 installed[].fileName 里。
        inner.extraData = QJsonObject{
            {QStringLiteral("installed"),
             QJsonArray{QJsonObject{{QStringLiteral("fileName"), QStringLiteral("mods/gca.jar")},
                                    {QStringLiteral("versionNumber"), QStringLiteral("build.105")}}}},
            {QStringLiteral("transactionId"), QStringLiteral("tx-1")},
            {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}};
        controller.invoke(callFor(QStringLiteral("mods.installFix"),
                                  {{QStringLiteral("projectId"), QStringLiteral("gca")},
                                   {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));
        // `fs.write` 的结果只有哈希：路径回参数取，工作区 id 也从参数取。
        inner.extraData = QJsonObject{{QStringLiteral("sha256"), QStringLiteral("abc")}};
        controller.invoke(callFor(QStringLiteral("fs.write"),
                                  {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                                   {QStringLiteral("content"), QStringLiteral("body")},
                                   {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));

        const QList<AgentRepairState::WriteRecord> writes = controller.repairState().writes;
        check(writes.size() == 3 && saves >= 3,
              "★ 写入流水：三次写各记一条，状态跟着落盘", QString::number(writes.size()));
        if (writes.size() == 3) {
            check(writes.at(0).tool == QStringLiteral("resources.install") &&
                      writes.at(0).paths ==
                          QStringList{QStringLiteral("mods/sodium-fabric-0.9.2+mc26.2.jar")} &&
                      writes.at(0).direct() &&
                      writes.at(0).backupId == QStringLiteral("backup-res-1"),
                  "★ 写入流水：直写原实例的一步带路径与撤销备份 id",
                  writes.at(0).paths.join(QLatin1Char(',')));
            check(writes.at(1).tool == QStringLiteral("mods.installFix") &&
                      writes.at(1).paths == QStringList{QStringLiteral("mods/gca.jar")} &&
                      !writes.at(1).direct() &&
                      writes.at(1).transactionId == QStringLiteral("tx-1") &&
                      writes.at(1).workspaceId == QStringLiteral("ws-1"),
                  "★ 写入流水：事务里的一步带事务与工作区",
                  writes.at(1).transactionId + QLatin1Char('/') + writes.at(1).workspaceId);
            check(writes.at(2).tool == QStringLiteral("fs.write") &&
                      writes.at(2).paths == QStringList{QStringLiteral("config/a.toml")} &&
                      writes.at(2).workspaceId == QStringLiteral("ws-1"),
                  "★ 写入流水：结果里没路径时回参数取",
                  writes.at(2).paths.join(QLatin1Char(',')));
        }

        // `mods.resolveProject`：文件名与平台版本号对不上的一律记下来。
        inner.extraData = QJsonObject{
            {QStringLiteral("fileName"),
             QStringLiteral("[钠] sodium-fabric-0.9.1+mc26.2.jar")},
            {QStringLiteral("versionNumber"), QStringLiteral("0.9.4-beta.1")},
            {QStringLiteral("projectId"), QStringLiteral("sodium")}};
        controller.invoke(callFor(QStringLiteral("mods.resolveProject"),
                                  {{QStringLiteral("fileName"),
                                    QStringLiteral("[钠] sodium-fabric-0.9.1+mc26.2.jar")}}));
        const QList<AgentRepairState::ResolvedProject> resolved =
            controller.repairState().resolvedProjects;
        check(resolved.size() == 1 && resolved.constFirst().mismatched() &&
                  resolved.constFirst().projectId == QStringLiteral("sodium"),
              "★ 认领记录：文件名与版本号不一致的条目记进状态",
              resolved.isEmpty() ? QString() : resolved.constFirst().versionNumber);

        // 封口签名：不可重试的错记一条，状态块里要能看见。
        inner.extraData = {};
        inner.failureCode = QStringLiteral("not_found");
        controller.invoke(callFor(QStringLiteral("resources.install"),
                                  {{QStringLiteral("kind"), QStringLiteral("mod")},
                                   {QStringLiteral("projectId"), QStringLiteral("sodium")}}));
        const QStringList sealed = controller.sealedSignatures();
        check(sealed.size() == 1 &&
                  sealed.constFirst().contains(QStringLiteral("resources.install")) &&
                  sealed.constFirst().contains(QStringLiteral("sodium")),
              "★ 封口签名：不可重试的调用带工具名与参数", sealed.join(QLatin1Char(';')));
    }


    // #294-1 同一批同参失败也去重。
    {
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();
        inner.failureCode = QStringLiteral("network_error");
        const Agent::ToolCall call = callFor(
            QStringLiteral("mods.listVersions"),
            {{QStringLiteral("projectId"), QStringLiteral("sodium")}});
        const AgentToolResult first = controller.invoke(call);
        check(first.status == AgentToolResult::Status::Error && inner.invokes == 1,
              "#294-1 同批失败去重：第一次真的执行了", first.summary);
        int reused = 0;
        for (int i = 0; i < 4; ++i) {
            const AgentToolResult again = controller.invoke(call);
            if (again.data.value(QStringLiteral("reusedRepeat")).toBool()) ++reused;
        }
        check(inner.invokes == 1 && reused == 4,
              "#294-1 同批失败去重：后 4 次同参调用复用那一条失败结果",
              QStringLiteral("invokes=%1 reused=%2").arg(inner.invokes).arg(reused));

        // 状态变了（写成功）之后同一份调用真的重跑，不能拿到写之前的旧结果。
        controller.noteStateChange(QStringLiteral("write"));
        inner.failureCode.clear();
        const AgentToolResult afterWrite = controller.invoke(call);
        check(inner.invokes == 2 && afterWrite.status == AgentToolResult::Status::Ok &&
                  !afterWrite.data.value(QStringLiteral("reusedRepeat")).toBool(),
              "#294-1 状态变化后同批缓存失效（读→写→读 不拿旧内容）",
              QStringLiteral("invokes=%1").arg(inner.invokes));
    }

    // ---------------------------------------------------------------- 阶段 C：工具调用失败的那几条
    {
        // 1) 模型自己给了真值的引用字段：不再被 `$from` 覆盖，步骤结果断档也不拒执行。
        const auto runWrite = [](bool stepOutputsRestored, bool literalArgument) {
            FakeInnerEngine inner;
            inner.extraData = QJsonObject{{QStringLiteral("transactionId"), QStringLiteral("tx-1")},
                                          {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}};
            AgentWorkflow workflow;
            workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
            AgentCompositeToolEngine composite;
            composite.addEngine(&inner);
            composite.setWorkflow(&workflow);
            AgentExecutionController controller;
            controller.setEngine(&composite);
            controller.setWorkflow(&workflow);
            controller.beginIncident();

            AgentPlanStep beginStep;
            beginStep.tool = QStringLiteral("repair.begin");
            beginStep.arguments =
                QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}};
            beginStep.reason = QStringLiteral("开事务");
            AgentPlanStep writeStep;
            writeStep.tool = QStringLiteral("fs.write");
            writeStep.arguments = QJsonObject{
                {QStringLiteral("path"), QStringLiteral("config/a.toml")},
                {QStringLiteral("content"), QStringLiteral("body")},
                {QStringLiteral("workspaceId"),
                 QJsonObject{{QStringLiteral("$from"),
                              QStringLiteral("step:0.result.data.workspaceId")}}}};
            writeStep.reason = QStringLiteral("改配置");
            AgentPlanStep verifyStep;
            verifyStep.tool = QStringLiteral("logs.search");
            verifyStep.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}};
            verifyStep.reason = QStringLiteral("验证");
            verifyStep.verify = true;
            QString planProblem;
            const bool submitted = workflow.submitPlan(
                QStringLiteral("阶段 C 字面值"), {beginStep, writeStep, verifyStep}, &planProblem);
            workflow.approvePlan(true);
            // 先把第 1 步跑完：计划停在第 2 步（fs.write），`$from` 指的就是第 1 步的结果。
            const AgentToolResult begun = controller.invoke(callFor(
                QStringLiteral("repair.begin"),
                QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}}));
            const int invokesAfterBegin = inner.invokes;

            // 重启之后的样子：内存里没有上一步的结果，状态文件里留着（或者连状态文件也没有）。
            AgentRepairState::State restored;
            restored.incidentId = QStringLiteral("incident-literal");
            restored.sessionId = QStringLiteral("session-literal");
            if (stepOutputsRestored) {
                restored.plan.stepOutputs = QJsonObject{
                    {QStringLiteral("0"),
                     QJsonObject{{QStringLiteral("transactionId"), QStringLiteral("tx-1")},
                                 {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}}};
            }
            controller.setRepairState(restored.sessionId, restored, nullptr);

            QJsonObject arguments{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                                  {QStringLiteral("content"), QStringLiteral("body")}};
            // 模型要么给真值，要么干脆不给（`{"$from":…}` 占位过不了参数校验）。
            if (literalArgument) arguments.insert(QStringLiteral("workspaceId"), QStringLiteral("ws-literal"));
            const AgentToolResult result = controller.invoke(callFor(QStringLiteral("fs.write"), arguments));
            return QJsonObject{{QStringLiteral("submitted"), submitted},
                               {QStringLiteral("begun"), begun.status == AgentToolResult::Status::Ok},
                               {QStringLiteral("status"), int(result.status)},
                               {QStringLiteral("errorCode"),
                                result.data.value(QStringLiteral("errorCode")).toString()},
                               {QStringLiteral("summary"), result.summary},
                               {QStringLiteral("invokes"), inner.invokes - invokesAfterBegin},
                               {QStringLiteral("routedWorkspaceId"),
                                inner.lastCall.arguments.value(QStringLiteral("workspaceId")).toString()}};
        };

        const QJsonObject restoredLiteral = runWrite(true, true);
        check(restoredLiteral.value(QStringLiteral("submitted")).toBool() &&
                  restoredLiteral.value(QStringLiteral("begun")).toBool() &&
                  restoredLiteral.value(QStringLiteral("status")).toInt() ==
                      int(AgentToolResult::Status::Ok) &&
                  restoredLiteral.value(QStringLiteral("routedWorkspaceId")).toString() ==
                      QStringLiteral("ws-literal"),
              "阶段 C：状态文件里有上一步结果时，模型给的 workspaceId 真值不被 $from 覆盖",
              restoredLiteral.value(QStringLiteral("routedWorkspaceId")).toString());

        const QJsonObject emptyLiteral = runWrite(false, true);
        check(emptyLiteral.value(QStringLiteral("status")).toInt() ==
                  int(AgentToolResult::Status::Ok) &&
                  emptyLiteral.value(QStringLiteral("invokes")).toInt() == 1 &&
                  emptyLiteral.value(QStringLiteral("routedWorkspaceId")).toString() ==
                      QStringLiteral("ws-literal"),
              "阶段 C：步骤结果断档时，模型给的字面值照样执行",
              emptyLiteral.value(QStringLiteral("summary")).toString());

        const QJsonObject emptyPlaceholder = runWrite(false, false);
        check(emptyPlaceholder.value(QStringLiteral("status")).toInt() ==
                  int(AgentToolResult::Status::Error) &&
                  emptyPlaceholder.value(QStringLiteral("invokes")).toInt() == 0 &&
                  emptyPlaceholder.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("missing_required_context"),
              "阶段 C：模型没给真值且步骤结果断档时照旧拒，并说明缺哪一步",
              emptyPlaceholder.value(QStringLiteral("summary")).toString());    }

    {
        // 1b) 步骤结果里的 id 类小标量落进状态文件。
        FakeInnerEngine inner;
        inner.extraData = QJsonObject{{QStringLiteral("transactionId"), QStringLiteral("tx-1")},
                                      {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}};
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentCompositeToolEngine composite;
        composite.addEngine(&inner);
        composite.setWorkflow(&workflow);
        AgentExecutionController controller;
        controller.setEngine(&composite);
        controller.setWorkflow(&workflow);
        controller.beginIncident();
        AgentPlanStep beginStep;
        beginStep.tool = QStringLiteral("repair.begin");
        beginStep.arguments =
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}};
        beginStep.reason = QStringLiteral("开事务");
        AgentPlanStep verifyStep;
        verifyStep.tool = QStringLiteral("logs.search");
        verifyStep.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}};
        verifyStep.reason = QStringLiteral("验证");
        verifyStep.verify = true;
        QString planProblem;
        check(workflow.submitPlan(QStringLiteral("落盘步骤结果"), {beginStep, verifyStep}, &planProblem),
              "阶段 C 夹具：计划可提交", planProblem);
        workflow.approvePlan(true);
        const AgentToolResult begun = controller.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}}}));
        const QJsonObject outputs = controller.repairState().plan.stepOutputs;
        check(begun.status == AgentToolResult::Status::Ok &&
                  outputs.value(QStringLiteral("0")).toObject().value(QStringLiteral("workspaceId")) ==
                      QStringLiteral("ws-1") &&
                  outputs.value(QStringLiteral("0")).toObject().value(QStringLiteral("transactionId")) ==
                      QStringLiteral("tx-1"),
              "阶段 C：步骤结果里的 workspaceId / transactionId 落进持久化状态",
              QString::fromUtf8(QJsonDocument(outputs).toJson(QJsonDocument::Compact)));
    }

    {
        // 2) 现场指纹变了（又崩了一次 / 文件被改过）：按故障事件计的预算跟着作废。
        FakeInnerEngine inner;
        AgentExecutionController controller;
        controller.setEngine(&inner);
        QString fingerprint = QStringLiteral("fp-1");
        AgentRepairState::State state;
        state.incidentId = QStringLiteral("incident-fp");
        state.sessionId = QStringLiteral("session-fp");
        controller.setRepairState(state.sessionId, state, [&fingerprint] { return fingerprint; });

        check(controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot"),
                                         {{QStringLiteral("reportId"),
                                           QStringLiteral("crash-1.txt")}}))
                  .status == AgentToolResult::Status::Ok,
              "阶段 C 夹具：第一次快照照常执行");
        controller.noteStateChange(QStringLiteral("test"));
        // 换一份报告 = 另一个签名：证据复用与去重都拦不住，预算才是这一发的闸。
        const AgentToolResult sameScene =
            controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot"),
                                      {{QStringLiteral("reportId"), QStringLiteral("crash-2.txt")}}));
        check(sameScene.status == AgentToolResult::Status::Error &&
                  sameScene.summary.contains(QStringLiteral("预算")),
              "阶段 C：现场没变时快照预算照旧用完就拒", sameScene.summary);

        fingerprint = QStringLiteral("fp-2");
        const AgentToolResult newScene =
            controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot"),
                                      {{QStringLiteral("reportId"), QStringLiteral("crash-2.txt")}}));
        check(newScene.status == AgentToolResult::Status::Ok,
              "阶段 C：现场指纹变了就当新现场，快照可以再采一次", newScene.summary);
    }

    {
        // 3) 证据 id 统一编号：三个诊断工具各回一个 `E1`，控制器重编成 E1 / E2 / E3。
        FakeInnerEngine inner;
        inner.tools.append(QStringLiteral("diagnostics.startup"));
        AgentExecutionController controller;
        controller.setEngine(&inner);
        controller.beginIncident();
        const AgentToolResult first = controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        const AgentToolResult second =
            controller.invoke(callFor(QStringLiteral("diagnostics.startup")));
        const AgentToolResult third = controller.invoke(callFor(QStringLiteral("logs.search"),
                                                                {{QStringLiteral("query"),
                                                                  QStringLiteral("ERROR")}}));
        const auto idOf = [](const AgentToolResult &result) {
            const QJsonArray evidence = result.data.value(QStringLiteral("evidence")).toArray();
            return evidence.isEmpty()
                       ? QString()
                       : evidence.at(0).toObject().value(QStringLiteral("id")).toString();
        };
        const QStringList ids{idOf(first), idOf(second), idOf(third)};
        check(ids == QStringList{QStringLiteral("E1"), QStringLiteral("E2"), QStringLiteral("E3")} &&
                  controller.evidenceIds() ==
                      QStringList{QStringLiteral("E1"), QStringLiteral("E2"), QStringLiteral("E3")},
              "阶段 C：证据 id 按事故内全局编号，不再全是 E1", ids.join(QLatin1Char(',')));

        // 已经是全局号的 `evidenceIds`（`workflow.finish` 回显已知证据）不能再编一次：
        // 再编会把模型引用的 id 换成一条对不上的新号。
        FakeInnerEngine echoInner;
        echoInner.tools.append(QStringLiteral("diagnostics.startup"));
        echoInner.extraData =
            QJsonObject{{QStringLiteral("evidenceIds"), QJsonArray{QStringLiteral("E7")}}};
        AgentExecutionController echoController;
        echoController.setEngine(&echoInner);
        echoController.beginIncident();
        const AgentToolResult echo = echoController.invoke(callFor(QStringLiteral("logs.search"),
                                                                   {{QStringLiteral("query"),
                                                                     QStringLiteral("ERROR")}}));
        check(echo.data.value(QStringLiteral("evidenceIds")).toArray() ==
                  QJsonArray{QStringLiteral("E7")},
              "阶段 C：结果里回显的已知证据 id 原样保留，不再被重编",
              QString::fromUtf8(QJsonDocument(echo.data.value(QStringLiteral("evidenceIds")).toArray())
                                    .toJson(QJsonDocument::Compact)));

        // PR3：经 AgentCompositeToolEngine + AgentWorkflow 串联时，不因 workflow 刚写入本地 E1 而跳号，
        // 且 workflow.evidenceIds() 与 controller.evidenceIds() 同步一致。
        FakeInnerEngine syncInner;
        syncInner.tools.append(QStringLiteral("diagnostics.startup"));
        AgentWorkflow syncWorkflow;
        syncWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentCompositeToolEngine syncComposite;
        syncComposite.addEngine(&syncInner);
        syncComposite.setWorkflow(&syncWorkflow);
        AgentExecutionController syncController;
        syncController.setEngine(&syncComposite);
        syncController.setWorkflow(&syncWorkflow);
        syncController.beginIncident();
        const AgentToolResult s1 =
            syncController.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        const AgentToolResult s2 =
            syncController.invoke(callFor(QStringLiteral("diagnostics.startup")));
        const AgentToolResult s3 =
            syncController.invoke(callFor(QStringLiteral("logs.search"),
                                          {{QStringLiteral("query"), QStringLiteral("ERROR")}}));
        const QStringList syncedIds{idOf(s1), idOf(s2), idOf(s3)};
        const QStringList expectedIds{QStringLiteral("E1"), QStringLiteral("E2"), QStringLiteral("E3")};
        check(syncedIds == expectedIds &&
                  syncController.evidenceIds() == expectedIds &&
                  syncWorkflow.evidenceIds() == expectedIds,
              "PR3：复合引擎串联下证据 id 仍从 E1 起连续编号且同步至工作流",
              QStringLiteral("result=%1 ctrl=%2 wf=%3")
                  .arg(syncedIds.join(QLatin1Char(',')),
                       syncController.evidenceIds().join(QLatin1Char(',')),
                       syncWorkflow.evidenceIds().join(QLatin1Char(','))));
    }

    {
        // 4) `workflow.reportBlocked` 的文本上限放宽：1000+ 字的 detail 不再被本地校验拒。
        const QJsonObject blocked = AgentExecutionController::blockedSchema();
        const QJsonObject properties = blocked.value(QStringLiteral("properties")).toObject();
        check(properties.value(QStringLiteral("detail")).toObject().value(QStringLiteral("maxLength")) ==
                  2000 &&
                  properties.value(QStringLiteral("task")).toObject().value(QStringLiteral("maxLength")) ==
                  400,
              "阶段 C：reportBlocked 的 detail / task 上限放宽",
              QString::number(properties.value(QStringLiteral("detail")).toObject()
                                  .value(QStringLiteral("maxLength")).toInt()));
        QString problem;
        check(AgentToolRegistry::validateArguments(
                  blocked,
                  QJsonObject{{QStringLiteral("task"), QString(300, QLatin1Char('a'))},
                              {QStringLiteral("reason"), QStringLiteral("missing_information")},
                              {QStringLiteral("detail"), QString(1200, QLatin1Char('b'))}},
                  &problem),
              "阶段 C：1200 字的 detail 通过本地校验", problem);
    }

    // ---------------------------------------------------------------- M7：事务上下文自动注入
    {
        AgentRepairTransactionStore store;
        AgentRepairTransactionRecord tx;
        tx.id = AgentRepairTransactionStore::newId();
        tx.instanceId = QStringLiteral("m7-inject-") +
                        QUuid::createUuid().toString(QUuid::WithoutBraces);
        tx.workspaceId = QStringLiteral("ws-m7-injected");
        tx.state = QStringLiteral("ready");
        tx.baseline = QJsonObject{{QStringLiteral("mods/a.jar"), QStringLiteral("hash")}};
        QString txProblem;
        check(store.create(tx, &txProblem), "M7 注入：活动事务夹具创建", txProblem);

        FakeInnerEngine inner;
        inner.tools.append(QStringLiteral("mods.remove"));
        inner.tools.append(QStringLiteral("settings.set"));
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        workflow.setInstanceId(tx.instanceId);
        AgentCompositeToolEngine composite;
        composite.addEngine(&inner);
        composite.setWorkflow(&workflow);
        AgentExecutionController controller;
        controller.setEngine(&composite);
        controller.setWorkflow(&workflow);
        controller.beginIncident();

        const QJsonObject writeArgs{{QStringLiteral("projectId"), QStringLiteral("123456")}};
        const QJsonObject verifyArgs{{QStringLiteral("milestone"), QStringLiteral("main_menu")}};
        QString planProblem;
        QList<AgentPlanStep> steps;
        AgentPlanStep beginStep;
        beginStep.tool = QStringLiteral("repair.begin");
        beginStep.arguments =
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
        beginStep.reason = QStringLiteral("开事务");
        steps.append(beginStep);
        AgentPlanStep writeStep;
        writeStep.tool = QStringLiteral("mods.installFix");
        writeStep.arguments = writeArgs;
        writeStep.reason = QStringLiteral("装模组");
        steps.append(writeStep);
        AgentPlanStep verifyStep;
        verifyStep.tool = QStringLiteral("repair.verify");
        verifyStep.arguments = verifyArgs;
        verifyStep.reason = QStringLiteral("验证");
        verifyStep.verify = true;
        steps.append(verifyStep);
        check(workflow.submitPlan(QStringLiteral("M7 自动注入"), steps, &planProblem),
              "M7 注入：计划可省略 workspaceId / transactionId 提交", planProblem);
        workflow.approvePlan(true);

        const AgentToolResult begun = controller.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}}));
        check(begun.status == AgentToolResult::Status::Ok && workflow.nextStepIndex() == 1,
              "M7 注入：计划第 1 步 repair.begin 照常推进", begun.summary);

        const AgentToolResult wrote = controller.invoke(
            callFor(QStringLiteral("mods.installFix"), writeArgs));
        check(wrote.status == AgentToolResult::Status::Ok &&
                  inner.lastCall.arguments.value(QStringLiteral("workspaceId")).toString() ==
                      tx.workspaceId,
              "M7 注入：mods.installFix 省略 workspaceId 自动填入活动事务工作区",
              inner.lastCall.arguments.value(QStringLiteral("workspaceId")).toString());
        check(workflow.nextStepIndex() == 2,
              "M7 注入：注入后的参数仍算计划这一步",
              QString::number(workflow.nextStepIndex()));

        const AgentToolResult verified = controller.invoke(
            callFor(QStringLiteral("repair.verify"), verifyArgs));
        check(verified.status == AgentToolResult::Status::Ok &&
                  inner.lastCall.arguments.value(QStringLiteral("transactionId")).toString() ==
                      tx.id,
              "M7 注入：repair.verify 省略 transactionId 自动填入活动事务",
              inner.lastCall.arguments.value(QStringLiteral("transactionId")).toString());
        check(workflow.nextStepIndex() == 3,
              "M7 注入：repair.verify 步骤推进完成",
              QString::number(workflow.nextStepIndex()));

        // 显式给出的值不被注入覆盖：错误值保留到引擎，由引擎按原规则报 transaction_conflict /
        // invalid_arguments。
        FakeInnerEngine explicitInner;
        AgentWorkflow explicitWorkflow;
        explicitWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        explicitWorkflow.setInstanceId(tx.instanceId);
        AgentCompositeToolEngine explicitComposite;
        explicitComposite.addEngine(&explicitInner);
        explicitComposite.setWorkflow(&explicitWorkflow);
        AgentExecutionController explicitController;
        explicitController.setEngine(&explicitComposite);
        explicitController.setWorkflow(&explicitWorkflow);
        explicitController.beginIncident();
        const AgentToolResult explicitWrong = explicitController.invoke(callFor(
            QStringLiteral("fs.write"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("content"), QStringLiteral("body")},
                        {QStringLiteral("workspaceId"), QStringLiteral("ws-wrong")}}));
        check(explicitWrong.status == AgentToolResult::Status::Ok &&
                  explicitInner.lastCall.arguments.value(QStringLiteral("workspaceId"))
                          .toString() == QStringLiteral("ws-wrong"),
              "M7 注入：显式 workspaceId 不被活动事务覆盖（由引擎判不匹配）",
              explicitInner.lastCall.arguments.value(QStringLiteral("workspaceId")).toString());

        // 没有活动事务时不注入；单步写照常派发（#500），逐次确认由引擎与审批闸判。
        FakeInnerEngine noTxInner;
        AgentWorkflow noTxWorkflow;
        noTxWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        noTxWorkflow.setInstanceId(QStringLiteral("m7-no-tx-") +
                                   QUuid::createUuid().toString(QUuid::WithoutBraces));
        AgentCompositeToolEngine noTxComposite;
        noTxComposite.addEngine(&noTxInner);
        noTxComposite.setWorkflow(&noTxWorkflow);
        AgentExecutionController noTxController;
        noTxController.setEngine(&noTxComposite);
        noTxController.setWorkflow(&noTxWorkflow);
        noTxController.beginIncident();
        const int before = noTxInner.invokes;
        const AgentToolResult noTx = noTxController.invoke(callFor(
            QStringLiteral("fs.write"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("content"), QStringLiteral("body")}}));
        check(noTx.status == AgentToolResult::Status::Ok &&
                  !noTxInner.lastCall.arguments.contains(QStringLiteral("workspaceId")) &&
                  noTxInner.invokes == before + 1,
              "#500：没有活动事务时不注入，单步写照常派发", noTx.summary);

        check(store.updateState(tx.id, QStringLiteral("rolled_back"), QString(), &txProblem),
              "M7 注入：活动事务夹具收尾", txProblem);
    }

    // ---------------------------------------------------------------- P0：$from 先解析再校验 + repair.diff/mods.bisect 自动注入 + argumentsError 防御
    {
        AgentRepairTransactionStore store;
        AgentRepairTransactionRecord tx;
        tx.id = AgentRepairTransactionStore::newId();
        tx.instanceId = QStringLiteral("p0-ctx-") +
                        QUuid::createUuid().toString(QUuid::WithoutBraces);
        tx.workspaceId = QStringLiteral("ws-p0-ctx");
        tx.state = QStringLiteral("ready");
        tx.baseline = QJsonObject{{QStringLiteral("mods/a.jar"), QStringLiteral("hash")}};
        QString txProblem;
        check(store.create(tx, &txProblem), "P0：活动事务夹具创建", txProblem);

        FakeInnerEngine inner;
        inner.tools.append(QStringLiteral("repair.diff"));
        inner.tools.append(QStringLiteral("loader.install"));
        inner.tools.append(QStringLiteral("loader.attach"));
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        workflow.setInstanceId(tx.instanceId);
        AgentCompositeToolEngine composite;
        composite.addEngine(&inner);
        composite.setWorkflow(&workflow);
        AgentExecutionController controller;
        controller.setEngine(&composite);
        controller.setWorkflow(&workflow);
        controller.beginIncident();

        // 1. repair.diff 省略 transactionId、mods.bisect 省略 workspaceId 均自动注入。
        const AgentToolResult diffRes = controller.invoke(callFor(QStringLiteral("repair.diff")));
        check(diffRes.status == AgentToolResult::Status::Ok &&
                  inner.lastCall.arguments.value(QStringLiteral("transactionId")).toString() ==
                      tx.id,
              "P0：repair.diff 省略 transactionId 自动注入活动事务",
              diffRes.summary);
        const AgentToolResult bisectRes =
            controller.invoke(callFor(QStringLiteral("mods.bisect")));
        check(bisectRes.status == AgentToolResult::Status::Ok &&
                  inner.lastCall.arguments.value(QStringLiteral("workspaceId")).toString() ==
                      tx.workspaceId,
              "P0：mods.bisect 省略 workspaceId 自动注入活动工作区",
              bisectRes.summary);

        // 2. 计划中非 workspaceId/transactionId 必填字段（loader.attach.loaderId）使用 $from，
        //    调用时省略 loaderId 应先解析再校验通过。
        AgentPlanStep installStep;
        installStep.tool = QStringLiteral("loader.install");
        installStep.arguments = QJsonObject{{QStringLiteral("loaderVersion"), QStringLiteral("0.16.0")}};
        installStep.reason = QStringLiteral("安装加载器");
        AgentPlanStep attachStep;
        attachStep.tool = QStringLiteral("loader.attach");
        attachStep.arguments = QJsonObject{
            {QStringLiteral("loaderId"),
             QJsonObject{{QStringLiteral("$from"), QStringLiteral("step:0.result.data.loaderId")}}}};
        attachStep.reason = QStringLiteral("切换加载器");
        AgentPlanStep verifyStep;
        verifyStep.tool = QStringLiteral("instance.context");
        verifyStep.arguments = QJsonObject{};
        verifyStep.reason = QStringLiteral("验证");
        verifyStep.verify = true;
        QString planProblem;
        check(workflow.submitPlan(QStringLiteral("P0 $from 顺序测试"),
                                  {installStep, attachStep, verifyStep}, &planProblem),
              "P0：$from 必填字段计划提交", planProblem);
        workflow.approvePlan(true);
        inner.extraData = QJsonObject{{QStringLiteral("loaderId"), QStringLiteral("fabric-0.16.0")}};
        const AgentToolResult installed =
            controller.invoke(callFor(QStringLiteral("loader_install"), installStep.arguments));
        check(installed.status == AgentToolResult::Status::Ok && workflow.nextStepIndex() == 1,
              "P0：loader_install（线上名）推进计划第 0 步", installed.summary);
        const AgentToolResult attached =
            controller.invoke(callFor(QStringLiteral("loader_attach"), QJsonObject{}));
        check(attached.status == AgentToolResult::Status::Ok &&
                  inner.lastCall.arguments.value(QStringLiteral("loaderId")).toString() ==
                      QStringLiteral("fabric-0.16.0") &&
                  workflow.nextStepIndex() == 2,
              "P0：loader_attach 省略 $from 必填字段时先解析再校验通过", attached.summary);

        // 3. argumentsError 防御：不派发给内层引擎，返回 invalid_arguments 且不封口。
        Agent::ToolCall badCall = callFor(QStringLiteral("instance.context"));
        badCall.argumentsError = QStringLiteral("unterminated object");
        const int beforeBad = inner.invokes;
        const AgentToolResult badRes = controller.invoke(badCall);
        check(badRes.status == AgentToolResult::Status::Error &&
                  badRes.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments") &&
                  inner.invokes == beforeBad,
              "P0：控制器直接拒收 argumentsError 调用且不派发", badRes.summary);

        check(store.updateState(tx.id, QStringLiteral("rolled_back"), QString(), &txProblem),
              "P0：活动事务夹具收尾", txProblem);
    }

    // ---------------------------------------------------------------- P1：封口收紧、计划拒收恢复与成功才扣预算
    {
        // 1. elevation_required / permission_denied / budget_exceeded / insufficient_space 不封死。
        const QStringList nonSealedCodes{QStringLiteral("elevation_required"),
                                         QStringLiteral("permission_denied"),
                                         QStringLiteral("budget_exceeded"),
                                         QStringLiteral("insufficient_space")};
        for (const QString &code : nonSealedCodes) {
            FakeInnerEngine inner;
            inner.failureCode = code;
            AgentExecutionController controller;
            controller.setEngine(&inner);
            controller.beginIncident();
            const Agent::ToolCall call = callFor(
                QStringLiteral("mods.analyzeCompatibility"),
                {{QStringLiteral("offline"), true}});
            const AgentToolResult first = controller.invoke(call);
            controller.beginToolBatch();
            const AgentToolResult second = controller.invoke(call);
            check(first.status == AgentToolResult::Status::Error &&
                      second.status == AgentToolResult::Status::Error &&
                      inner.invokes == 2 &&
                      controller.sealedSignatures().isEmpty(),
                  "P1：非永久失败错误码不被 m_hardFailures 封死",
                  code + QStringLiteral(" invokes=%1").arg(inner.invokes));
        }

        // 2. not_found 在指纹未变时仍封口；外部现场指纹变化后自动解封。
        {
            FakeInnerEngine inner;
            inner.failureCode = QStringLiteral("not_found");
            QString fp = QStringLiteral("fp-v1");
            AgentExecutionController controller;
            controller.setEngine(&inner);
            controller.setRepairState(QStringLiteral("s-p1-fp"), AgentRepairState::State{},
                                      [&fp] { return fp; });
            controller.beginIncident();
            const Agent::ToolCall call = callFor(
                QStringLiteral("resources.install"),
                {{QStringLiteral("kind"), QStringLiteral("mod")},
                 {QStringLiteral("projectId"), QStringLiteral("sodium")}});
            controller.invoke(call);
            const AgentToolResult sealedSameFp = controller.invoke(call);
            check(inner.invokes == 1 && sealedSameFp.summary.contains(QStringLiteral("未再执行")),
                  "P1：not_found 指纹未变时仍保持封口", sealedSameFp.summary);
            fp = QStringLiteral("fp-v2");
            inner.failureCode.clear();
            const AgentToolResult unsealed = controller.invoke(call);
            check(inner.invokes == 2 && unsealed.status == AgentToolResult::Status::Ok,
                  "P1：not_found 指纹变化后自动解封并重查", unsealed.summary);
        }

        // 3. m_planRejects 用尽后不写硬封口；新调用只读工具成功后清零并允许重交计划。
        {
            FakeInnerEngine inner;
            AgentExecutionController controller;
            controller.setEngine(&inner);
            AgentWorkflow workflow;
            workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
            controller.setWorkflow(&workflow);
            controller.beginIncident();

            const Agent::ToolCall badPlan = callFor(
                QStringLiteral("workflow.submitPlan"),
                {{QStringLiteral("goal"), QStringLiteral("修一下")},
                 {QStringLiteral("steps"), QJsonArray{}}});
            controller.invoke(badPlan);
            controller.invoke(badPlan);
            const AgentToolResult blocked = controller.invoke(badPlan);
            check(blocked.status == AgentToolResult::Status::Error &&
                      blocked.summary.contains(QStringLiteral("不再接受")) &&
                      controller.sealedSignatures().isEmpty(),
                  "P1：计划拒收超限时不额外写入硬封口", blocked.summary);

            const AgentToolResult readOk = controller.invoke(
                callFor(QStringLiteral("logs.search"),
                        {{QStringLiteral("query"), QStringLiteral("ERROR")}}));
            check(readOk.status == AgentToolResult::Status::Ok,
                  "P1：计划拒收后只读工具补查成功", readOk.summary);
            const QJsonObject legalStep{
                {QStringLiteral("tool"), QStringLiteral("logs.search")},
                {QStringLiteral("arguments"),
                 QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}}},
                {QStringLiteral("reason"), QStringLiteral("看一眼日志")}};
            const AgentToolResult resubmitted = controller.invoke(callFor(
                QStringLiteral("workflow.submitPlan"),
                {{QStringLiteral("goal"), QStringLiteral("重新提交")},
                 {QStringLiteral("steps"), QJsonArray{legalStep}}}));
            check(resubmitted.status == AgentToolResult::Status::Ok,
                  "P1：补查只读信息后 m_planRejects 清零并放行合法计划",
                  resubmitted.summary);
        }

        // 4. 失败调用与被拒审批不扣预算，成功执行才扣 1 次。
        {
            FakeInnerEngine inner;
            AgentExecutionController controller;
            controller.setEngine(&inner);
            controller.beginIncident();

            inner.failureCode = QStringLiteral("network_error");
            const AgentToolResult failedSnap =
                controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
            check(failedSnap.status == AgentToolResult::Status::Error &&
                      failedSnap.data.value(QStringLiteral("budget")).toObject()
                              .value(QStringLiteral("used")).toInt(-1) == 0,
                  "P1：失败调用不扣预算",
                  QString::fromUtf8(QJsonDocument(failedSnap.data.value(QStringLiteral("budget")).toObject())
                                        .toJson(QJsonDocument::Compact)));
            inner.failureCode.clear();
            controller.beginToolBatch();
            const AgentToolResult okSnap =
                controller.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
            check(okSnap.status == AgentToolResult::Status::Ok &&
                      okSnap.data.value(QStringLiteral("budget")).toObject()
                              .value(QStringLiteral("used")).toInt(-1) == 1,
                  "P1：首次失败后改对再调仍能执行且预算只扣 1 次", okSnap.summary);

            // 审批被拒不扣预算；批准成功才扣 1 次。
            AgentExecutionController::Limits limits = AgentExecutionController::Limits::defaults();
            limits.perTool.insert(QStringLiteral("logs.search"), 1);
            controller.setLimits(limits);
            inner.approvalTools = {QStringLiteral("logs.search")};
            const Agent::ToolCall searchCall = callFor(
                QStringLiteral("logs.search"),
                {{QStringLiteral("query"), QStringLiteral("WARN")}});
            const AgentToolResult card1 = controller.invoke(searchCall);
            const QString id1 = card1.approval.value(QStringLiteral("approvalId")).toString();
            const AgentToolResult denied = controller.resolveApproval(id1, false);
            check(denied.status == AgentToolResult::Status::Error &&
                      denied.data.value(QStringLiteral("budget")).toObject()
                              .value(QStringLiteral("used")).toInt(-1) == 0,
                  "P1：审批拒绝不扣预算", denied.summary);
            controller.beginToolBatch();
            const AgentToolResult card2 = controller.invoke(searchCall);
            const QString id2 = card2.approval.value(QStringLiteral("approvalId")).toString();
            check(card2.status == AgentToolResult::Status::ApprovalRequired && !id2.isEmpty(),
                  "P1：审批拒绝后下一批可重新发起审批", card2.summary);
            const AgentToolResult approved = controller.resolveApproval(id2, true);
            check(approved.status == AgentToolResult::Status::Ok &&
                      approved.data.value(QStringLiteral("budget")).toObject()
                              .value(QStringLiteral("used")).toInt(-1) == 1,
                  "P1：审批批准成功后预算扣 1 次", approved.summary);
        }
    }

}
