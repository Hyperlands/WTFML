/**
 * @file AgentWorkflowEngine.cpp
 * @brief 计划卡与完成闸（见 .hpp）。
 */

#include "AgentWorkflowEngine.hpp"

#include "AgentApprovalPolicy.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUuid>

#include <algorithm>

namespace {

QJsonObject objectSchema(const QStringList &required, const QJsonObject &properties) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("required"), QJsonArray::fromStringList(required)},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

/// 计划/报告都是模型自己写的结构化数据，透传不进 egress 判定；这里只填一个说明字段。
QJsonObject planEgress() {
    return QJsonObject{{QStringLiteral("kind"), QStringLiteral("workflow-plan")},
                       {QStringLiteral("decision"), QStringLiteral("confirm")},
                       {QStringLiteral("reason"), QCoreApplication::translate("AgentWorkflowEngine", "计划不含文件内容")}};
}

/// 计划步骤数组的 Schema：`workflow.submitPlan` 与 `workflow.amendPlan` 共用一份。
QJsonObject stepsArraySchema() {
    // 不再卡 20 步（2026-11-27 产品确认）：模组多的整合包要能一次列完。
    return QJsonObject{
            {QStringLiteral("type"), QStringLiteral("array")},
            {QStringLiteral("minItems"), 1},
            {QStringLiteral("items"),
             QJsonObject{
                 {QStringLiteral("type"), QStringLiteral("object")},
                 {QStringLiteral("required"),
                  QJsonArray::fromStringList({QStringLiteral("tool"),
                                              QStringLiteral("arguments"),
                                              QStringLiteral("reason")})},
                 {QStringLiteral("properties"),
                  QJsonObject{
                      {QStringLiteral("tool"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 64}}},
                      {QStringLiteral("arguments"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("object")}}},
                      {QStringLiteral("reason"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 600}}},
                      {QStringLiteral("verify"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
                      {QStringLiteral("rollback"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 600}}}}},
                 {QStringLiteral("additionalProperties"), false}}}};
}

}  // namespace

QList<AgentToolSpec> AgentWorkflowEngine::specs() {
    QList<AgentToolSpec> list;
    list.append(AgentToolSpec{
        QStringLiteral("workflow.submitPlan"), QCoreApplication::translate("AgentWorkflowEngine", "提交修复计划"),
        QStringLiteral("Submit a structured repair plan for user approval."),
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("goal"), QStringLiteral("steps")},
                     {{QStringLiteral("goal"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 1000}}},
                      {QStringLiteral("steps"), stepsArraySchema()}})});
    // #304：一步失败之后不重开事务、不重交整份计划 —— 只改还没执行的那几格。
    AgentToolSpec amendSpec{
        QStringLiteral("workflow.amendPlan"),
        QCoreApplication::translate("AgentWorkflowEngine", "修改剩余计划步骤"),
        QStringLiteral("After a step fails, replace only the steps not yet run (planSteps, same "
                       "shape as workflow.submitPlan). Executed steps, their results and the open "
                       "transaction are kept; the new steps need one approval. Use this instead of "
                       "resubmitting the whole plan."),
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("planSteps")},
                     {{QStringLiteral("planSteps"), stepsArraySchema()},
                      {QStringLiteral("reason"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 600}}}})};
    amendSpec.argAliases = {{QStringLiteral("steps"), QStringLiteral("planSteps")}};
    list.append(amendSpec);
    list.append(AgentToolSpec{
        QStringLiteral("workflow.finish"), QCoreApplication::translate("AgentWorkflowEngine", "提交完成报告"),
        QStringLiteral("Submit the final report. Needs an approved plan, a verification step and "
                       "evidence; after workflow.reportBlocked only report, unresolved and status "
                       "needs_user. Optional: rootCause, status, evidenceIds."),
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("report")},
                     {{QStringLiteral("report"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 8000}}},
                      {QStringLiteral("unresolved"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 2000}}},
                      {QStringLiteral("rootCause"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 64},
                                   {QStringLiteral("description"),
                                    QStringLiteral("Crash rule id in UPPER_SNAKE_CASE, or unknown.")}}},
                      {QStringLiteral("status"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("enum"),
                                    QJsonArray::fromStringList(
                                        {QStringLiteral("fixed_verified"),
                                         QStringLiteral("fixed_unverified"),
                                         QStringLiteral("mitigated"),
                                         QStringLiteral("not_fixed"),
                                         QStringLiteral("needs_user")})}}},
                      {QStringLiteral("evidenceIds"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                   {QStringLiteral("maxItems"), 64},
                                   {QStringLiteral("items"),
                                    QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                {QStringLiteral("maxLength"), 64}}}}}})});
    list.append(AgentToolSpec{
        QStringLiteral("workflow.startNewIncident"),
        QCoreApplication::translate("AgentWorkflowEngine", "开始新的处置"),
        QStringLiteral("玩家明确换了一个与当前处置无关的新问题时调用：清空当前计划与证据，开始新的处置；对话记录保留。同一问题的追问不要调用。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("summary")},
                     {{QStringLiteral("summary"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 300}}}})});
    return list;
}

bool AgentWorkflowEngine::isWorkflowTool(const QString &internalName) {
    return internalName == QStringLiteral("workflow.submitPlan") ||
           internalName == QStringLiteral("workflow.amendPlan") ||
           internalName == QStringLiteral("workflow.finish") ||
           internalName == QStringLiteral("workflow.startNewIncident");
}

AgentWorkflowEngine::AgentWorkflowEngine(AgentWorkflow *workflow) : m_workflow(workflow) {}

QJsonArray AgentWorkflowEngine::schemas() const {
    QJsonArray result;
    for (const AgentToolSpec &item : specs()) {
        result.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), AgentToolRegistry::wireName(item.name)},
                         {QStringLiteral("description"), item.description},
                         {QStringLiteral("parameters"), item.schema}}}});
    }
    return result;
}

bool AgentWorkflowEngine::handles(const QString &internalName) const {
    return isWorkflowTool(internalName);
}

void AgentWorkflowEngine::discardApproval(const QString &approvalId) {
    m_pending.remove(approvalId);
}

void AgentWorkflowEngine::cancelPending() { m_pending.clear(); }

AgentToolResult AgentWorkflowEngine::errorResult(Agent::ErrorKind kind,
                                                 const QString &message,
                                                 const QString &errorCode) const {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    // 标准错误码：控制器按码判可重试/封口，报告里的失败分类才不是一律 unknown。
    if (!errorCode.isEmpty()) result.data.insert(QStringLiteral("errorCode"), errorCode);
    return result;
}

AgentToolResult AgentWorkflowEngine::invoke(const Agent::ToolCall &call) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    if (m_workflow == nullptr) {
        // 引擎没接上工作流：这个入口本会话根本不可用，换参数重试也没用。
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentWorkflowEngine", "工作流未接入。"),
                           QStringLiteral("unsupported_operation"));
    }
    if (internal == QStringLiteral("workflow.submitPlan")) return handleSubmitPlan(call);
    if (internal == QStringLiteral("workflow.amendPlan")) return handleAmendPlan(call);
    if (internal == QStringLiteral("workflow.finish")) return handleFinish(call);
    if (internal == QStringLiteral("workflow.startNewIncident")) {
        return handleStartNewIncident(call);
    }
    return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentWorkflowEngine", "未知工具。"),
                       QStringLiteral("unsupported_operation"));
}

QList<AgentPlanStep> AgentWorkflowEngine::stepsFrom(const QJsonArray &array) {
    QList<AgentPlanStep> steps;
    for (const QJsonValue &value : array) {
        const QJsonObject object = value.toObject();
        AgentPlanStep step;
        step.tool = AgentToolRegistry::internalName(
            object.value(QStringLiteral("tool")).toString());
        const AgentToolSpec stepSpec = AgentToolRegistry::find(step.tool);
        QJsonObject stepArgs = object.value(QStringLiteral("arguments")).toObject();
        if (!stepSpec.name.isEmpty()) {
            stepArgs = AgentToolRegistry::normalizeToolArguments(
                step.tool, AgentToolRegistry::stripNullOptionals(stepSpec.schema, stepArgs));
        }
        step.arguments = stepArgs;
        step.reason = object.value(QStringLiteral("reason")).toString();
        step.verify = object.value(QStringLiteral("verify")).toBool(false);
        // schema 收 `rollback`，解析时也留着：计划卡与计划预览要显示每步的回退方式。
        step.rollback = object.value(QStringLiteral("rollback")).toString();
        steps.append(step);
    }
    return steps;
}

AgentToolResult AgentWorkflowEngine::planCard(const Agent::ToolCall &call, const QString &goal,
                                              const QList<AgentPlanStep> &steps) {
    Pending pending;
    pending.goal = goal;
    pending.steps = steps;
    const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QJsonObject request = AgentApprovalPolicy::request(
        call.name, QCoreApplication::translate("AgentWorkflowEngine", "修复计划"),
        m_instanceName ? m_instanceName() : QString(), goal,
        m_workflow->planPreview(), QString(),
        QCoreApplication::translate("AgentWorkflowEngine", "开启 Auto-safe 后，授权范围内的步骤自动执行。其他操作仍受权限和审批限制。") +
            QCoreApplication::translate("AgentWorkflowEngine",
                                        "可重试的失败（事务冲突、工作区登记失效、网络、超时）原地重发同一步不需要再次批准。"),
        planEgress());
    request.insert(QStringLiteral("approvalId"), approvalId);
    request.insert(QStringLiteral("plan"), m_workflow->planJson());
    // 每一步执行时还会不会单独弹卡（决定 2 的逐次清单）：用户在批准之前就能看到。
    // 与 `plan.steps` 同序同长；界面上的标注归 C1-2，这里只给数据。
    QJsonArray confirmEachTime;
    for (const AgentPlanStep &step : steps) {
        Agent::ToolCall stepCall;
        stepCall.name = step.tool;
        stepCall.arguments = step.arguments;
        confirmEachTime.append(AgentApprovalPolicy::alwaysConfirm(stepCall));
    }
    request.insert(QStringLiteral("confirmEachTime"), confirmEachTime);
    m_pending.insert(approvalId, pending);
    AgentToolResult result;
    result.status = AgentToolResult::Status::ApprovalRequired;
    result.summary = QCoreApplication::translate("AgentWorkflowEngine", "待批准计划：%1（%2 步）").arg(goal).arg(steps.size());
    result.approval = request;
    return result;
}

AgentToolResult AgentWorkflowEngine::handleSubmitPlan(const Agent::ToolCall &call) {
    const QString goal = call.arguments.value(QStringLiteral("goal")).toString();
    const QList<AgentPlanStep> steps = stepsFrom(call.arguments.value(QStringLiteral("steps")).toArray());
    const auto stage = m_workflow->stage();
    if (m_workflow->planApproved() &&
        (stage == AgentWorkflowStage::Execute || stage == AgentWorkflowStage::Verify)) {
        const auto approved = m_workflow->planSteps();
        const auto combinedStepArguments = [](const AgentPlanStep &step) {
            QJsonObject merged = step.arguments;
            for (auto it = step.deferredArguments.constBegin();
                 it != step.deferredArguments.constEnd(); ++it) {
                merged.insert(it.key(), it.value());
            }
            return merged;
        };
        const bool sameSteps = std::equal(
            steps.cbegin(), steps.cend(), approved.cbegin(), approved.cend(),
            [&combinedStepArguments](const AgentPlanStep &left, const AgentPlanStep &right) {
                return AgentToolRegistry::internalName(left.tool) ==
                           AgentToolRegistry::internalName(right.tool) &&
                       combinedStepArguments(left) == combinedStepArguments(right) &&
                       left.verify == right.verify;
            });
        if (sameSteps) {
            AgentApprovalPolicy::Context policyContext;
            policyContext.planReused = true;
            const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
            if (verdict.action == AgentApprovalPolicy::Action::Block) {
                // 复用已批准计划被拒：按审批规则给出的原因原样报回去。
                return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                                   QStringLiteral("unsupported_operation"));
            }
            if (verdict.action == AgentApprovalPolicy::Action::Allow) {
                AgentToolResult result;
                result.status = AgentToolResult::Status::Ok;
                result.summary = m_workflow->statusLine();
                result.data = QJsonObject{{QStringLiteral("plan"), m_workflow->planJson()},
                                          {QStringLiteral("workflow"), m_workflow->statusJson()},
                                          {QStringLiteral("reusedRepeat"), true}};
                return result;
            }
        }
    }
    // 先过审批再提交：不能让 submitPlan() 先把工作流状态改掉再报错。
    const AgentApprovalPolicy::Verdict verdict =
        AgentApprovalPolicy::decide(call, AgentApprovalPolicy::Context{});
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("unsupported_operation"));
    }
    QString problem;
    if (!m_workflow->submitPlan(goal, steps, &problem)) {
        // 计划被本地校验拒收属于参数问题：模型改完可以再交，不该按"到此为止"封口。
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("invalid_arguments"));
    }
    return planCard(call, goal, m_workflow->planSteps());
}

AgentToolResult AgentWorkflowEngine::handleAmendPlan(const Agent::ToolCall &call) {
    // 先判能不能改：不能改就别把新步骤读进来，报错里也不该混进"你交的步骤哪一行不对"。
    if (!m_workflow->canAmendPlan()) {
        AgentToolResult out = errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate(
                "AgentWorkflowEngine",
                "当前没有可修改的计划：仅已批准且未全部执行完的计划可以修改剩余步骤。"
                "尚未提交计划时，请先使用 workflow.submitPlan；计划已结束时，请重新提交整份计划。"),
            QStringLiteral("missing_required_context"));
        out.data.insert(QStringLiteral("canAmendPlan"), false);
        return out;
    }
    const QJsonObject canonical = AgentToolRegistry::canonicalArguments(
        AgentToolRegistry::find(QStringLiteral("workflow.amendPlan")), call.arguments);
    const QList<AgentPlanStep> steps =
        stepsFrom(canonical.value(QStringLiteral("planSteps")).toArray());
    const AgentApprovalPolicy::Verdict verdict =
        AgentApprovalPolicy::decide(call, AgentApprovalPolicy::Context{});
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("unsupported_operation"));
    }
    QString problem;
    const int executed = m_workflow->nextStepIndex();
    const QString goal = m_workflow->planGoal();
    if (!m_workflow->amendPlan(steps, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("invalid_arguments"));
    }
    AgentToolResult card = planCard(call, goal, m_workflow->planSteps());
    card.data.insert(QStringLiteral("amended"), true);
    card.data.insert(QStringLiteral("startIndex"), executed);
    card.data.insert(QStringLiteral("executedSteps"), executed);
    card.data.insert(QStringLiteral("remainingSteps"), int(steps.size()));
    return card;
}

AgentToolResult AgentWorkflowEngine::handleFinish(const Agent::ToolCall &call) {
    QString schemaProblem;
    const AgentToolSpec finishSpec = AgentToolRegistry::find(QStringLiteral("workflow.finish"));
    if (!finishSpec.name.isEmpty() &&
        !AgentToolRegistry::validateArguments(finishSpec.schema, call.arguments, &schemaProblem)) {
        return errorResult(Agent::ErrorKind::ToolError, schemaProblem,
                           QStringLiteral("invalid_arguments"));
    }
    const QString report = call.arguments.value(QStringLiteral("report")).toString();
    const QString unresolved = call.arguments.value(QStringLiteral("unresolved")).toString();
    if (report.trimmed().isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentWorkflowEngine", "报告不能为空。"),
                           QStringLiteral("invalid_arguments"));
    }
    QString problem;
    if (!m_workflow->canFinish(&problem)) {
        // 完成闸没过：把还缺的东西说清楚，按参数/上下文问题回，别封成不可重试。
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("missing_required_context"));
    }
    const AgentApprovalPolicy::Context policyContext;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action != AgentApprovalPolicy::Action::Allow) {
        // 走到这里只有「要用户点头」或「策略拒绝」两种：都归授权。
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }
    // 受阻之后提交的报告不是“修好了”，是“这条路缺东西”。状态分开报，别把两者混成一个。
    // 必须在 markFinished() 之前取：那一步会把阶段推到 Report。
    // 模型自报的 status 只能往保守方向收：受阻一律 needs_user；未受阻时填 fixed_verified 或不填都
    // 仍给 "fixed"，交由 AgentExecutionController 的里程碑保险决定最终是 fixed 还是 fixed_unverified。
    const bool blocked = m_workflow->blocked();
    const bool hasRootCause = call.arguments.contains(QStringLiteral("rootCause"));
    const bool hasStatus = call.arguments.contains(QStringLiteral("status"));
    const bool hasEvidenceIds = call.arguments.contains(QStringLiteral("evidenceIds"));
    const QString claimedStatus =
        hasStatus ? call.arguments.value(QStringLiteral("status")).toString() : QString();
    QString status;
    if (blocked) {
        status = QStringLiteral("needs_user");
    } else if (hasStatus && claimedStatus != QStringLiteral("fixed_verified")) {
        status = claimedStatus;
    } else {
        status = QStringLiteral("fixed");
    }
    // 无控制器路径用工作流证据兜底；经过 AgentExecutionController 时会用全量已知证据覆盖。
    const QStringList knownEvidence = m_workflow->evidenceIds();
    QStringList citedEvidence;
    QStringList unknownEvidence;
    if (hasEvidenceIds) {
        for (const QJsonValue &item : call.arguments.value(QStringLiteral("evidenceIds")).toArray()) {
            const QString id = item.toString();
            if (knownEvidence.contains(id)) {
                if (!citedEvidence.contains(id)) citedEvidence.append(id);
            } else {
                if (!unknownEvidence.contains(id)) unknownEvidence.append(id);
            }
        }
    }
    m_workflow->markFinished();
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = blocked
                         ? QCoreApplication::translate(
                               "AgentWorkflowEngine", "已提交受阻报告（等待用户处理）。")
                         : QCoreApplication::translate("AgentWorkflowEngine", "已提交完成报告。");
    QJsonObject data{{QStringLiteral("report"), report},
                     {QStringLiteral("unresolved"), unresolved},
                     {QStringLiteral("status"), status},
                     {QStringLiteral("evidenceIds"), QJsonArray::fromStringList(knownEvidence)},
                     {QStringLiteral("workflow"), m_workflow->statusJson()}};
    if (hasRootCause) {
        data.insert(QStringLiteral("rootCause"),
                    call.arguments.value(QStringLiteral("rootCause")).toString());
    }
    if (hasStatus) {
        data.insert(QStringLiteral("claimedStatus"), claimedStatus);
    }
    if (hasEvidenceIds) {
        data.insert(QStringLiteral("citedEvidenceIds"), QJsonArray::fromStringList(citedEvidence));
        data.insert(QStringLiteral("unknownEvidenceIds"), QJsonArray::fromStringList(unknownEvidence));
    }
    result.data = data;
    return result;
}

AgentToolResult AgentWorkflowEngine::handleStartNewIncident(const Agent::ToolCall &call) {
    const QString summary = call.arguments.value(QStringLiteral("summary")).toString().trimmed();
    if (summary.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentWorkflowEngine", "新问题摘要不能为空。"),
                           QStringLiteral("invalid_arguments"));
    }
    const AgentApprovalPolicy::Verdict verdict =
        AgentApprovalPolicy::decide(call, AgentApprovalPolicy::Context{});
    if (verdict.action != AgentApprovalPolicy::Action::Allow) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }
    // 不在这里调工作流/执行控制器重置：先把本次结果交回，在下一次请求之前由外层重置，
    // 避免执行控制器跑着本次调用时 `beginIncident()` 清掉 `m_approvalPlanIndex`。
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary =
        QCoreApplication::translate("AgentWorkflowEngine", "已开始新的处置：%1").arg(summary);
    result.data = QJsonObject{{QStringLiteral("summary"), summary},
                              {QStringLiteral("newIncident"), true}};
    return result;
}

AgentToolResult AgentWorkflowEngine::resolveApproval(const QString &approvalId, bool approved) {
    if (!m_pending.contains(approvalId)) {
        // 这张计划卡已经决定过或已作废：与当前审批状态冲突，重放同一张卡没有意义。
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentWorkflowEngine", "审批请求已失效。"),
                           QStringLiteral("transaction_conflict"));
    }
    m_pending.remove(approvalId);
    m_workflow->approvePlan(approved);
    if (!approved) {
        return errorResult(Agent::ErrorKind::ApprovalDenied,
                           QCoreApplication::translate("AgentWorkflowEngine", "用户拒绝了修复计划；计划已作废，停止执行写操作。"),
                           QStringLiteral("permission_denied"));
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = QCoreApplication::translate("AgentWorkflowEngine", "计划已批准（%1 步），按顺序执行。")
                         .arg(m_workflow->planSteps().size());
    result.data = QJsonObject{{QStringLiteral("plan"), m_workflow->planJson()},
                              {QStringLiteral("stage"), m_workflow->stageName()}};
    return result;
}
