/**
 * @file AgentTestLaunchToolEngine.cpp
 * @brief `instance.testLaunch` 的参数、审批与异步交付（见 .hpp）。
 */

#include "AgentTestLaunchToolEngine.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentDiagnosticProjection.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QUuid>

namespace {

constexpr int kDefaultTimeoutSeconds = 120;
constexpr int kDefaultSettleSeconds = 10;
constexpr int kMaxTimeoutSeconds = 600;
constexpr int kMaxSettleSeconds = 60;
constexpr int kMaxRepeat = 3;

QJsonObject stringField(const QString &type, int maxLength) {
    return QJsonObject{{QStringLiteral("type"), type}, {QStringLiteral("maxLength"), maxLength}};
}

QJsonObject integerField(int maximum) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                       {QStringLiteral("maximum"), maximum}};
}

QJsonObject enumField(const QStringList &values) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("enum"), QJsonArray::fromStringList(values)}};
}

QJsonObject objectSchema(const QJsonObject &properties) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

AgentToolSpec spec() {
    const QJsonObject quickPlay = objectSchema(
        {{QStringLiteral("world"), stringField(QStringLiteral("string"), 128)}});
    const QJsonObject schema{
        {QStringLiteral("type"), QStringLiteral("object")},
        {QStringLiteral("properties"),
         QJsonObject{
             {QStringLiteral("workspaceId"), stringField(QStringLiteral("string"), 80)},
             {QStringLiteral("timeoutSeconds"), integerField(kMaxTimeoutSeconds)},
             {QStringLiteral("settleSeconds"), integerField(kMaxSettleSeconds)},
             {QStringLiteral("milestone"),
              enumField({QStringLiteral("process_started"), QStringLiteral("main_menu"),
                         QStringLiteral("world_loaded")})},
             {QStringLiteral("repeat"), integerField(kMaxRepeat)},
             {QStringLiteral("quickPlay"), quickPlay},
             {QStringLiteral("captureLogs"),
              QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
             {QStringLiteral("expect"),
              enumField({QStringLiteral("stable"), QStringLiteral("crash")})},
             {QStringLiteral("keepWorkspace"),
              QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")},
                          {QStringLiteral("description"),
                           QStringLiteral("Keep the temporary workspace after the run. By default "
                                          "a workspace created for this call is deleted once the "
                                          "run ends; logs stay readable via logArtifactId and "
                                          "logRefs.")}}},
         }},
        {QStringLiteral("additionalProperties"), false}};
    return AgentToolSpec{QStringLiteral("instance.testLaunch"),
                         QCoreApplication::translate("AgentTestLaunchToolEngine", "测试启动"),
                         QStringLiteral("在隔离工作区用启动器自己的启动流程跑一次游戏，"  // i18n-ignore
                                        "等待主菜单/世界/崩溃或超时；不改原实例。"),  // i18n-ignore
                         AgentRisk::Command, schema};
}

QJsonObject localEgress() {
    return QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                       {QStringLiteral("decision"), QStringLiteral("auto")},
                       {QStringLiteral("reason"),
                        QCoreApplication::translate("AgentTestLaunchToolEngine",
                                                    "测试启动仅在本机工作区进行，不发送文件内容")},
                       {QStringLiteral("redactionHits"), 0}};
}

bool safeRelativeName(const QString &value) {
    return !value.isEmpty() && !value.contains(QLatin1Char('/')) &&
           !value.contains(QLatin1Char('\\')) && value != QStringLiteral(".") &&
           value != QStringLiteral("..");
}

}  // namespace

AgentTestLaunchToolEngine::AgentTestLaunchToolEngine(AgentLaunchHost *host,
                                                     ContextProvider provider)
    : m_host(host), m_provider(std::move(provider)) {}

AgentTestLaunchToolEngine::~AgentTestLaunchToolEngine() { m_alive->store(false); }

QList<AgentToolSpec> AgentTestLaunchToolEngine::specs() {
    return {spec()};
}

bool AgentTestLaunchToolEngine::parseOptions(const QJsonObject &arguments,
                                             AgentTestLaunchOptions *options,
                                             QString *problem) {
    if (options == nullptr) return false;
    *options = AgentTestLaunchOptions{};

    const QJsonValue timeoutValue = arguments.value(QStringLiteral("timeoutSeconds"));
    if (!timeoutValue.isUndefined() && !timeoutValue.isNull()) {
        if (!timeoutValue.isDouble()) {
            if (problem != nullptr) *problem = QStringLiteral("timeoutSeconds must be an integer.");
            return false;
        }
        options->timeoutSeconds = timeoutValue.toInt();
        if (options->timeoutSeconds < 1 || options->timeoutSeconds > kMaxTimeoutSeconds) {
            if (problem != nullptr) *problem = QStringLiteral("timeoutSeconds must be between 1 and 600.");
            return false;
        }
    } else {
        options->timeoutSeconds = kDefaultTimeoutSeconds;
    }

    const QJsonValue settleValue = arguments.value(QStringLiteral("settleSeconds"));
    if (!settleValue.isUndefined() && !settleValue.isNull()) {
        if (!settleValue.isDouble()) {
            if (problem != nullptr) *problem = QStringLiteral("settleSeconds must be an integer.");
            return false;
        }
        options->settleSeconds = settleValue.toInt();
        if (options->settleSeconds < 0 || options->settleSeconds > kMaxSettleSeconds) {
            if (problem != nullptr) *problem = QStringLiteral("settleSeconds must be between 0 and 60.");
            return false;
        }
    } else {
        options->settleSeconds = kDefaultSettleSeconds;
    }

    const QJsonValue repeatValue = arguments.value(QStringLiteral("repeat"));
    if (!repeatValue.isUndefined() && !repeatValue.isNull()) {
        if (!repeatValue.isDouble()) {
            if (problem != nullptr) *problem = QStringLiteral("repeat must be an integer.");
            return false;
        }
        options->repeat = repeatValue.toInt();
        if (options->repeat < 1 || options->repeat > kMaxRepeat) {
            if (problem != nullptr) *problem = QStringLiteral("repeat must be between 1 and 3.");
            return false;
        }
    } else {
        options->repeat = 1;
    }

    const QString milestone = arguments.value(QStringLiteral("milestone")).toString();
    if (!milestone.isEmpty() && !AgentTestLaunchMilestones::validMilestone(milestone)) {
        if (problem != nullptr) *problem = QStringLiteral("milestone only supports process_started/main_menu/world_loaded.");
        return false;
    }
    options->milestone = AgentTestLaunchMilestones::normalizeMilestone(milestone);

    const QString expect = arguments.value(QStringLiteral("expect")).toString();
    if (!expect.isEmpty() && expect != QStringLiteral("stable") && expect != QStringLiteral("crash")) {
        if (problem != nullptr) *problem = QStringLiteral("expect only supports stable/crash.");
        return false;
    }
    options->expectCrash = expect == QStringLiteral("crash");

    const QJsonValue capture = arguments.value(QStringLiteral("captureLogs"));
    if (!capture.isUndefined() && !capture.isNull()) {
        if (!capture.isBool()) {
            if (problem != nullptr) *problem = QStringLiteral("captureLogs must be a boolean.");
            return false;
        }
        options->captureLogs = capture.toBool();
    }

    const QJsonValue keepWorkspace = arguments.value(QStringLiteral("keepWorkspace"));
    if (!keepWorkspace.isUndefined() && !keepWorkspace.isNull()) {
        if (!keepWorkspace.isBool()) {
            if (problem != nullptr) *problem = QStringLiteral("keepWorkspace must be a boolean.");
            return false;
        }
        options->keepWorkspace = keepWorkspace.toBool();
    }

    const QJsonValue quickPlay = arguments.value(QStringLiteral("quickPlay"));
    if (!quickPlay.isUndefined() && !quickPlay.isNull()) {
        if (!quickPlay.isObject()) {
            if (problem != nullptr) *problem = QStringLiteral("quickPlay must be an object.");
            return false;
        }
        const QJsonObject object = quickPlay.toObject();
        const QString world = object.value(QStringLiteral("world")).toString();
        if (!world.isEmpty()) {
            if (!safeRelativeName(world)) {
                if (problem != nullptr) *problem = QStringLiteral("quickPlay.world must be a world name without path separators.");
                return false;
            }
            options->quickPlayWorld = world;
        }
    }

    if (options->milestone == QStringLiteral("world_loaded") && options->quickPlayWorld.isEmpty()) {
        if (problem != nullptr) *problem = QStringLiteral("milestone=world_loaded requires quickPlay.world.");
        return false;
    }
    return true;
}

QJsonObject AgentTestLaunchToolEngine::summaryJson(const AgentTestLaunchSummary &summary,
                                                   const QString &symptomKey) {
    QJsonArray runs;
    QJsonArray evidence;
    int evidenceIndex = 1;
    struct ResolvedRun {
        QString failureSummary;
        QJsonArray failureSignals;
        QJsonArray nonFatalSignals;
        AgentDiagnosticProjection::ModResolutionFindings findings;
    };
    auto resolveRun = [](const AgentTestLaunchRunResult &run) {
        ResolvedRun resolved;
        const AgentDiagnosticProjection::LaunchFailureFindings computed =
            AgentDiagnosticProjection::launchFailureFindings(run.logTail);
        // 环境噪音不论这一轮成没成都给（宿主算好的优先），不参与失败结论。
        resolved.nonFatalSignals =
            run.nonFatalSignals.isEmpty() ? computed.nonFatalSignals : run.nonFatalSignals;
        // 达到目标里程碑且未崩溃/未超时的一轮不再把非致命 stderr 噪音提升成 failureSummary。
        const bool succeeded = run.milestoneReached && !run.crashed && !run.timedOut;
        if (!succeeded) {
            resolved.failureSummary =
                run.failureSummary.isEmpty() ? computed.summary : run.failureSummary;
            resolved.failureSignals =
                run.failureSignals.isEmpty() ? computed.failureSignals : run.failureSignals;
            resolved.findings = AgentDiagnosticProjection::modResolutionFindings(run.logTail);
            if (resolved.failureSummary.isEmpty() &&
                (run.crashed || run.timedOut || !run.crashTriggers.isEmpty())) {
                if (!run.detail.isEmpty()) {
                    resolved.failureSummary = run.detail;
                } else if (!run.crashTriggers.isEmpty()) {
                    resolved.failureSummary =
                        QCoreApplication::translate("AgentTestLaunchToolEngine", "触发失败判定：%1")
                            .arg(run.crashTriggers.join(QStringLiteral(", ")));
                }
            }
        }
        return resolved;
    };
    // 症状键与本次致命信号比对：任何一条信号的标题、异常类型或片段里还留着它，就算没解决。
    const QString trimmedSymptom = symptomKey.trimmed();
    const auto symptomHit = [&trimmedSymptom](const QJsonArray &signalArray) {
        if (trimmedSymptom.isEmpty()) return false;
        for (const QJsonValue &value : signalArray) {
            const QJsonObject signal = value.toObject();
            const QStringList fields{signal.value(QStringLiteral("headline")).toString(),
                                     signal.value(QStringLiteral("exceptionType")).toString(),
                                     signal.value(QStringLiteral("excerpt")).toString()};
            for (const QString &field : fields) {
                if (field.contains(trimmedSymptom, Qt::CaseInsensitive)) return true;
            }
        }
        return false;
    };
    bool anySymptomHit = false;
    for (const AgentTestLaunchRunResult &run : summary.runs) {
        QJsonArray refs;
        const ResolvedRun resolved = resolveRun(run);
        if (symptomHit(resolved.failureSignals)) anySymptomHit = true;
        // 证据片段优先用一眼结论；没有结论时回退 detail（再没有才用 loader 的冲突摘要）。
        QString excerpt = !resolved.failureSummary.isEmpty() ? resolved.failureSummary
                                                              : run.detail;
        if (excerpt.isEmpty()) excerpt = resolved.findings.firstConflict();
        excerpt = excerpt.left(400);
        for (const QString &ref : run.logRefs) {
            refs.append(ref);
            evidence.append(QJsonObject{
                {QStringLiteral("id"), QStringLiteral("E%1").arg(evidenceIndex++)},
                {QStringLiteral("kind"), QStringLiteral("test-launch")},
                {QStringLiteral("source"), ref},
                {QStringLiteral("capturedAt"),
                 QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
                {QStringLiteral("excerpt"), excerpt},
            });
        }
        runs.append(QJsonObject{
            {QStringLiteral("processStarted"), run.processStarted},
            {QStringLiteral("exitCode"), run.exitCode},
            {QStringLiteral("startupPhase"), run.startupPhase},
            {QStringLiteral("milestoneReached"), run.milestoneReached},
            {QStringLiteral("crashed"), run.crashed},
            {QStringLiteral("timedOut"), run.timedOut},
            {QStringLiteral("newCrashReport"), run.newCrashReport},
            {QStringLiteral("stoppedAfterSettle"), run.stoppedAfterSettle},
            {QStringLiteral("durationMs"), run.durationMs},
            {QStringLiteral("detail"), run.detail},
            {QStringLiteral("failureSummary"), resolved.failureSummary},
            {QStringLiteral("failureSignals"), resolved.failureSignals},
            {QStringLiteral("nonFatalSignals"), resolved.nonFatalSignals},
            {QStringLiteral("preExistingCrashFiles"),
             QJsonArray::fromStringList(run.preExistingCrashFiles)},
            {QStringLiteral("crashTriggers"), QJsonArray::fromStringList(run.crashTriggers)},
            {QStringLiteral("logRefs"), refs},
            // 只留 artifact id；日志尾仅在失败时放顶层一份，避免 runs[] 重复膨胀。
            {QStringLiteral("logArtifactId"), run.logArtifactId},
            {QStringLiteral("modResolution"), resolved.findings.toJson()},
        });
    }
    // 顶层给一份"一眼能读"的结论：最后一次运行的结果 + 它那一轮日志的 artifact。
    const AgentTestLaunchRunResult last = summary.runs.isEmpty()
                                              ? AgentTestLaunchRunResult{}
                                              : summary.runs.constLast();
    const ResolvedRun lastResolved = resolveRun(last);
    QJsonObject result{
        {QStringLiteral("ok"), summary.ok},
        {QStringLiteral("success"), summary.ok},
        {QStringLiteral("launchId"), summary.launchId},
        {QStringLiteral("workspaceId"), summary.workspaceId},
        {QStringLiteral("workspaceKept"), summary.workspaceKept},
        {QStringLiteral("problem"), summary.problem},
        {QStringLiteral("milestone"), last.startupPhase},
        {QStringLiteral("milestoneReached"), last.milestoneReached},
        {QStringLiteral("exitCode"), last.exitCode},
        {QStringLiteral("crashDetected"), last.crashed || last.newCrashReport},
        {QStringLiteral("failureSummary"), lastResolved.failureSummary},
        {QStringLiteral("failureSignals"), lastResolved.failureSignals},
        {QStringLiteral("nonFatalSignals"), lastResolved.nonFatalSignals},
        {QStringLiteral("preExistingCrashFiles"),
         QJsonArray::fromStringList(last.preExistingCrashFiles)},
        {QStringLiteral("crashTriggers"), QJsonArray::fromStringList(last.crashTriggers)},
        {QStringLiteral("testAccountMode"),
         summary.testAccountMode.isEmpty() ? QStringLiteral("offline_dummy")
                                           : summary.testAccountMode},
        // 本次症状是否已经不在致命信号里（没有症状键时按「全不命中」算 true）。
        {QStringLiteral("targetSymptomResolved"), !anySymptomHit},
        {QStringLiteral("logArtifactId"), last.logArtifactId},
        {QStringLiteral("modResolution"), lastResolved.findings.toJson()},
        {QStringLiteral("runs"), runs},
        {QStringLiteral("evidence"), evidence},
    };
    if (!summary.ok && !last.logTail.isEmpty()) {
        result.insert(QStringLiteral("logTail"), last.logTail);
    }
    return result;
}

QJsonArray AgentTestLaunchToolEngine::schemas() const {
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

bool AgentTestLaunchToolEngine::handles(const QString &internalName) const {
    return internalName == QStringLiteral("instance.testLaunch");
}

AgentToolResult AgentTestLaunchToolEngine::errorResult(Agent::ErrorKind kind,
                                                       const QString &message,
                                                       const QString &errorCode) const {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    // 标准错误码：`AgentToolError` 按码判可重试与封口，报告里的失败分类才分得开。
    if (!errorCode.isEmpty()) result.data.insert(QStringLiteral("errorCode"), errorCode);
    return result;
}

AgentToolResult AgentTestLaunchToolEngine::invoke(const Agent::ToolCall &call) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    if (!handles(internal)) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentTestLaunchToolEngine", "未知工具。"),
                           QStringLiteral("unsupported_operation"));
    }
    if (m_active) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentTestLaunchToolEngine", "已有一个测试启动在运行。"),
                           QStringLiteral("missing_required_context"));
    }
    const AgentToolSpec toolSpec = specs().constFirst();
    QString problem;
    if (!AgentToolRegistry::validateArguments(toolSpec.schema, call.arguments, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("invalid_arguments"));
    }
    AgentTestLaunchOptions options;
    if (!parseOptions(call.arguments, &options, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("invalid_arguments"));
    }
    if (m_host == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentTestLaunchToolEngine", "测试启动宿主未接入。"),
                           QStringLiteral("unsupported_operation"));
    }
    QString contextProblem;
    const AgentToolContext context =
        m_provider != nullptr ? m_provider(&contextProblem) : AgentToolContext{};
    if (!contextProblem.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, contextProblem,
                           QStringLiteral("missing_required_context"));
    }
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentTestLaunchToolEngine", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
    if (!workspaceId.isEmpty() &&
        (workspaceId.size() > 80 || workspaceId.contains(QLatin1Char('/')) ||
         workspaceId.contains(QLatin1Char('\\')))) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentTestLaunchToolEngine", "workspaceId 不合法。"),
                           QStringLiteral("invalid_arguments"));
    }

    AgentApprovalPolicy::Context policyContext;
    policyContext.sessionId = context.sessionId;
    policyContext.instanceId = context.instanceId;
    policyContext.strictEgress = context.strictEgress;
    policyContext.permissionMode = context.permissionMode;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }

    const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    Pending pending;
    pending.call = call;
    pending.context = context;
    pending.options = options;
    pending.workspaceId = workspaceId;
    m_pending.insert(approvalId, pending);
    if (verdict.action == AgentApprovalPolicy::Action::Allow) {
        return resolveApproval(approvalId, true);
    }

    const QString summary =
        QCoreApplication::translate(
            "AgentTestLaunchToolEngine",
            "在隔离工作区启动「%1」：最多 %2 秒，里程碑 %3，共运行 %4 次。")
            .arg(context.instanceName.isEmpty() ? context.instanceId : context.instanceName)
            .arg(options.timeoutSeconds)
            .arg(options.milestone)
            .arg(options.repeat);
    const QString preview =
        QCoreApplication::translate("AgentTestLaunchToolEngine",
                                    "工作区：%1；观察窗口 %2 秒；期望：%3；%4")
            .arg(workspaceId.isEmpty()
                     ? QCoreApplication::translate("AgentTestLaunchToolEngine", "新建临时工作区")
                     : QCoreApplication::translate("AgentTestLaunchToolEngine", "沿用现有工作区"))
            .arg(options.settleSeconds)
            .arg(options.expectCrash
                     ? QCoreApplication::translate("AgentTestLaunchToolEngine", "复现崩溃")
                     : QCoreApplication::translate("AgentTestLaunchToolEngine", "稳定运行至里程碑"))
            .arg(options.quickPlayWorld.isEmpty()
                     ? QCoreApplication::translate("AgentTestLaunchToolEngine", "不进入世界")
                     : QCoreApplication::translate("AgentTestLaunchToolEngine", "进入副本世界 %1")
                           .arg(options.quickPlayWorld));
    QJsonObject request = AgentApprovalPolicy::request(
        internal, QCoreApplication::translate("AgentTestLaunchToolEngine", "测试启动"), pending.context.instanceName, summary, preview,
        QString(), QCoreApplication::translate("AgentTestLaunchToolEngine", "仅写入隔离工作区，原实例不作任何改动。"), localEgress());
    request.insert(QStringLiteral("approvalId"), approvalId);
    AgentToolResult result;
    result.status = AgentToolResult::Status::ApprovalRequired;
    result.summary = summary;
    result.approval = request;
    return result;
}

AgentToolResult AgentTestLaunchToolEngine::resolveApproval(const QString &approvalId,
                                                           bool approved) {
    if (!m_pending.contains(approvalId)) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentTestLaunchToolEngine", "审批请求已失效。"),
                           QStringLiteral("transaction_conflict"));
    }
    const Pending pending = m_pending.take(approvalId);
    if (!approved) {
        AgentToolResult result = errorResult(
            Agent::ErrorKind::ApprovalDenied, QCoreApplication::translate("AgentTestLaunchToolEngine", "用户拒绝了本次测试启动；未启动进程。"));
        result.data = QJsonObject{{QStringLiteral("denied"), true},
                                  {QStringLiteral("errorCode"),
                                   QStringLiteral("permission_denied")}};
        return result;
    }
    if (m_active) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentTestLaunchToolEngine", "已有一个测试启动在运行。"),
                           QStringLiteral("missing_required_context"));
    }
    if (m_host == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentTestLaunchToolEngine", "测试启动宿主未接入。"),
                           QStringLiteral("unsupported_operation"));
    }

    m_active = true;
    m_activeCall = pending.call;
    const Agent::ToolCall activeCall = pending.call;
    QString problem;
    // 会话 id 塞进 options：日志 artifact 要落到这条会话下面，模型才能用 artifact.read 看。
    AgentTestLaunchOptions options = pending.options;
    options.sessionId = pending.context.sessionId;
    const bool started = m_host->startTestLaunch(
        pending.context.instanceId, pending.workspaceId, options,
        [this, activeCall, alive = m_alive](const AgentTestLaunchSummary &summary) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            if (!m_active) return;  // 已取消/换代  // i18n-ignore
            m_active = false;
            m_activeCall = {};
            AgentToolResult out;
            out.data = summaryJson(summary);
            out.status = summary.ok ? AgentToolResult::Status::Ok : AgentToolResult::Status::Error;
            const QString failureSummary =
                out.data.value(QStringLiteral("failureSummary")).toString();
            out.summary = summary.ok
                              ? QCoreApplication::translate("AgentTestLaunchToolEngine", "测试启动达到目标。")
                              : (!summary.problem.isEmpty()
                                     ? summary.problem
                                     : (!failureSummary.isEmpty()
                                            ? failureSummary
                                            : QCoreApplication::translate("AgentTestLaunchToolEngine", "测试启动未达到目标。")));
            if (!summary.ok) {
                out.error.kind = Agent::ErrorKind::ToolError;
                out.error.message = out.summary;
                // 启动跑过但没达到目标：超时归 `timeout`，其余归 `verification_failed`，
                // 不落回 `unknown`。
                const bool timedOut =
                    !summary.runs.isEmpty() && summary.runs.constLast().timedOut;
                out.data.insert(QStringLiteral("errorCode"),
                                timedOut ? QStringLiteral("timeout")
                                         : QStringLiteral("verification_failed"));
            }
            if (m_sink) m_sink(activeCall, out);
        },
        &problem);
    if (!started) {
        m_active = false;
        m_activeCall = {};
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty() ? QCoreApplication::translate("AgentTestLaunchToolEngine", "测试启动未能开始。") : problem,
                           QStringLiteral("missing_required_context"));
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentTestLaunchToolEngine", "测试启动已开始，等待里程碑或超时…");
    return result;
}

void AgentTestLaunchToolEngine::cancelPending() {
    m_pending.clear();
    if (m_host != nullptr) m_host->cancelTestLaunch();
    const Agent::ToolCall call = m_activeCall;
    m_active = false;
    m_activeCall = {};
    if (m_sink && !call.name.isEmpty()) {
        AgentToolResult out = errorResult(Agent::ErrorKind::Cancelled,
                                          QCoreApplication::translate("AgentTestLaunchToolEngine", "本次测试启动已取消。"));
        m_sink(call, out);
    }
}
