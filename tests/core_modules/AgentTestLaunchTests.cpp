/**
 * @file AgentTestLaunchTests.cpp
 * @brief 测试启动：里程碑规则、参数解析、审批与异步结果交付。
 */

#include "Support.hpp"

#include "agent/AgentDiagnosticProjection.hpp"
#include "agent/AgentLaunchHost.hpp"
#include "agent/AgentTestLaunch.hpp"
#include "agent/AgentTestLaunchToolEngine.hpp"

#include <QJsonArray>
#include <QJsonObject>

namespace {

Agent::ToolCall callFor(const QJsonObject &arguments) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-test-launch");
    call.name = QStringLiteral("instance.testLaunch");
    call.arguments = arguments;
    return call;
}

class FakeLaunchHost final : public AgentLaunchHost {
public:
    bool startTestLaunch(const QString &instanceId, const QString &workspaceId,
                         const AgentTestLaunchOptions &options, const Completion &done,
                         QString *problem) override {
        Q_UNUSED(problem);
        started = true;
        lastInstanceId = instanceId;
        lastWorkspaceId = workspaceId;
        lastOptions = options;
        completion = done;
        return true;
    }
    void cancelTestLaunch() override { cancelled = true; }

    bool started = false;
    bool cancelled = false;
    QString lastInstanceId;
    QString lastWorkspaceId;
    AgentTestLaunchOptions lastOptions;
    Completion completion;
};

}  // namespace

void runAgentTestLaunchTests() {
    using M = AgentTestLaunchMilestones;
    check(M::isMainMenuLine(QStringLiteral("[Render thread/INFO]: Sound engine started")),
          "测试启动：主菜单标记");
    check(M::isMainMenuLine(QStringLiteral("OpenAL initialized")),
          "测试启动：OpenAL 也是主菜单标记");
    check(!M::isMainMenuLine(QStringLiteral("Created: 1024x512 textures-atlas")),
          "测试启动：纹理图集日志不算主菜单");
    check(M::isWorldLoadedLine(QStringLiteral("Preparing spawn area: 100%")),
          "测试启动：世界加载标记");
    check(M::isWorldLoadedLine(
              QStringLiteral("Steve[/127.0.0.1:51234] logged in with entity id 42 at (0.0, 64.0, 0.0)")),
          "测试启动：logged in with entity id 算进入世界");
    check(M::isWorldLoadedLine(QStringLiteral("Steve joined the game")),
          "测试启动：joined the game 算进入世界");
    check(M::isWorldLoadedLine(QStringLiteral("Loaded 142 advancements")),
          "测试启动：Loaded 142 advancements 算进入世界");
    check(!M::isWorldLoadedLine(QStringLiteral("Loaded 142 recipes")),
          "测试启动：recipes 日志不算进入世界");
    check(M::isCrashLine(QStringLiteral("---- Minecraft Crash Report ----")),
          "测试启动：崩溃报告标记");
    check(M::isCrashLine(QStringLiteral("java.lang.OutOfMemoryError: Java heap space")),
          "测试启动：OOM 标记");
    check(!M::isCrashLine(QStringLiteral("[Mod] caught an exception and continued")),
          "测试启动：普通异常日志不算崩溃");
    check(M::validMilestone(QStringLiteral("main_menu")) &&
              !M::validMilestone(QStringLiteral("menu")),
          "测试启动：里程碑枚举");
    check(M::normalizeMilestone(QStringLiteral("WORLD_LOADED")) ==
              QStringLiteral("world_loaded"),
          "测试启动：里程碑归一化");

    AgentTestLaunchOptions options;
    QString problem;
    check(AgentTestLaunchToolEngine::parseOptions({}, &options, &problem),
          "测试启动：空参数用默认值", problem);
    check(options.timeoutSeconds == 120 && options.settleSeconds == 10 && options.repeat == 1,
          "测试启动：默认超时/观察/重复");
    check(options.milestone == QStringLiteral("main_menu") && !options.expectCrash,
          "测试启动：默认里程碑与期望");

    const QJsonObject args{
        {QStringLiteral("timeoutSeconds"), 30},
        {QStringLiteral("settleSeconds"), 0},
        {QStringLiteral("milestone"), QStringLiteral("world_loaded")},
        {QStringLiteral("repeat"), 2},
        {QStringLiteral("expect"), QStringLiteral("crash")},
        {QStringLiteral("quickPlay"), QJsonObject{{QStringLiteral("world"), QStringLiteral("TestWorld")}}},
    };
    check(AgentTestLaunchToolEngine::parseOptions(args, &options, &problem),
          "测试启动：完整参数解析", problem);
    check(options.timeoutSeconds == 30 && options.settleSeconds == 0 && options.repeat == 2,
          "测试启动：数值参数生效");
    check(options.milestone == QStringLiteral("world_loaded") && options.expectCrash,
          "测试启动：枚举参数生效");
    check(options.quickPlayWorld == QStringLiteral("TestWorld"), "测试启动：世界名生效");
    check(!options.keepWorkspace, "测试启动：默认不留临时工作区");
    check(AgentTestLaunchToolEngine::parseOptions(
              QJsonObject{{QStringLiteral("keepWorkspace"), true}}, &options, &problem) &&
              options.keepWorkspace,
          "测试启动：keepWorkspace 生效", problem);
    check(!AgentTestLaunchToolEngine::parseOptions(
              QJsonObject{{QStringLiteral("keepWorkspace"), QStringLiteral("yes")}}, &options,
              &problem),
          "测试启动：keepWorkspace 必须是布尔值");

    check(!AgentTestLaunchToolEngine::parseOptions(
              QJsonObject{{QStringLiteral("timeoutSeconds"), 0}}, &options, &problem),
          "测试启动：超时下限");
    check(!AgentTestLaunchToolEngine::parseOptions(
              QJsonObject{{QStringLiteral("milestone"), QStringLiteral("world_loaded")}},
              &options, &problem),
          "测试启动：world_loaded 必须带世界");
    check(!AgentTestLaunchToolEngine::parseOptions(
              QJsonObject{{QStringLiteral("quickPlay"),
                           QJsonObject{{QStringLiteral("world"), QStringLiteral("../x")}}}},
              &options, &problem),
          "测试启动：世界名拒绝路径");

    check(!AgentToolRegistry::find(QStringLiteral("instance.testLaunch")).name.isEmpty(),
          "测试启动：工具已注册");
    const AgentToolSpec spec = AgentToolRegistry::find(QStringLiteral("instance.testLaunch"));
    check(spec.risk == AgentRisk::Command, "测试启动：风险等级是逐次执行");

    FakeLaunchHost host;
    AgentTestLaunchToolEngine engine(&host, [](QString *problem) {
        if (problem != nullptr) problem->clear();
        AgentToolContext context;
        context.instanceId = QStringLiteral("1.20.1-forge");
        context.instanceName = QStringLiteral("测试实例");
        context.sessionId = QStringLiteral("session-1");
        return context;
    });

    const Agent::ToolCall call = callFor(
        QJsonObject{{QStringLiteral("timeoutSeconds"), 20},
                    {QStringLiteral("settleSeconds"), 0}});
    AgentToolResult result = engine.invoke(call);
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "测试启动：先要审批");
    const QString approvalId = result.approval.value(QStringLiteral("approvalId")).toString();
    check(!approvalId.isEmpty(), "测试启动：审批 id 非空");
    check(result.approval.value(QStringLiteral("tool")).toString() ==
              QStringLiteral("instance.testLaunch"),
          "测试启动：审批卡工具名");

    result = engine.resolveApproval(approvalId, true);
    check(result.status == AgentToolResult::Status::Pending, "测试启动：批准后进入等待");
    check(host.started && host.lastInstanceId == QStringLiteral("1.20.1-forge"),
          "测试启动：宿主收到实例");
    check(host.lastOptions.timeoutSeconds == 20, "测试启动：宿主收到超时");

    bool delivered = false;
    AgentToolResult deliveredResult;
    engine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
        delivered = true;
        deliveredResult = value;
    });
    AgentTestLaunchSummary summary;
    summary.ok = true;
    summary.launchId = QStringLiteral("launch-1");
    summary.workspaceId = QStringLiteral("ws-1");
    summary.workspaceKept = true;
    AgentTestLaunchRunResult run;
    run.processStarted = true;
    run.milestoneReached = true;
    run.stoppedAfterSettle = true;
    run.startupPhase = QStringLiteral("main_menu");
    run.logRefs = {QStringLiteral("launch-1/latest.log")};
    summary.runs.append(run);
    host.completion(summary);
    check(delivered, "测试启动：结果异步交付");
    check(deliveredResult.status == AgentToolResult::Status::Ok,
          "测试启动：成功结果状态");
    check(deliveredResult.data.value(QStringLiteral("ok")).toBool(),
          "测试启动：结果里有 ok");
    check(deliveredResult.data.value(QStringLiteral("workspaceId")).toString() ==
              QStringLiteral("ws-1"),
          "测试启动：结果里有工作区 id");
    check(deliveredResult.data.value(QStringLiteral("evidence")).toArray().size() == 1,
          "测试启动：日志引用生成证据");

    // 启动跑过但没达到目标：超时归 timeout，其余归 verification_failed。
    for (const bool timedOut : {false, true}) {
        result = engine.invoke(call);
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "测试启动：失败复测仍要审批");
        result = engine.resolveApproval(
            result.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(result.status == AgentToolResult::Status::Pending,
              "测试启动：失败复测进入等待");
        AgentTestLaunchSummary failed;
        failed.ok = false;
        failed.launchId = QStringLiteral("launch-failed");
        failed.problem = QStringLiteral("没有达到里程碑");
        AgentTestLaunchRunResult failedRun;
        failedRun.processStarted = true;
        failedRun.timedOut = timedOut;
        failedRun.startupPhase =
            timedOut ? QStringLiteral("timed_out") : QStringLiteral("main_menu");
        failed.runs.append(failedRun);
        deliveredResult = {};
        host.completion(failed);
        const QString expected = timedOut ? QStringLiteral("timeout")
                                          : QStringLiteral("verification_failed");
        check(deliveredResult.status == AgentToolResult::Status::Error &&
                  deliveredResult.data.value(QStringLiteral("errorCode")).toString() == expected,
              QStringLiteral("测试启动：没达到目标时标 %1").arg(expected),
              deliveredResult.data.value(QStringLiteral("errorCode")).toString());
    }

    result = engine.invoke(call);
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "测试启动：第二次仍要审批");
    const QString secondId = result.approval.value(QStringLiteral("approvalId")).toString();
    result = engine.resolveApproval(secondId, false);
    check(result.error.kind == Agent::ErrorKind::ApprovalDenied,
          "测试启动：拒绝不启动进程");
    check(result.data.value(QStringLiteral("errorCode")).toString() ==
              QStringLiteral("permission_denied"),
          "测试启动：用户拒绝标 permission_denied");
    check(!host.cancelled, "测试启动：拒绝不调用取消");

    // ---------------------------------------------------------------- 失败返回带错误码
    result = engine.invoke(callFor(QJsonObject{{QStringLiteral("unknownField"), 1}}));
    check(result.status == AgentToolResult::Status::Error &&
              result.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("invalid_arguments"),
          "测试启动：schema 拒收标 invalid_arguments",
          result.data.value(QStringLiteral("errorCode")).toString());

    result = engine.invoke(callFor(QJsonObject{{QStringLiteral("timeoutSeconds"), 0}}));
    check(result.status == AgentToolResult::Status::Error &&
              result.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("invalid_arguments"),
          "测试启动：参数越界标 invalid_arguments",
          result.data.value(QStringLiteral("errorCode")).toString());

    result = engine.resolveApproval(QStringLiteral("expired-approval"), true);
    check(result.status == AgentToolResult::Status::Error &&
              result.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("transaction_conflict"),
          "测试启动：审批失效标 transaction_conflict",
          result.data.value(QStringLiteral("errorCode")).toString());

    result = engine.invoke(callFor(QJsonObject{{QStringLiteral("workspaceId"),
                                                QStringLiteral("../ws")}}));
    check(result.data.value(QStringLiteral("errorCode")).toString() ==
              QStringLiteral("invalid_arguments"),
          "测试启动：工作区 id 不合法标 invalid_arguments");

    AgentTestLaunchToolEngine unknownTool(&host, [](QString *problem) {
        if (problem != nullptr) problem->clear();
        AgentToolContext context;
        context.instanceId = QStringLiteral("1.20.1-forge");
        context.sessionId = QStringLiteral("session-1");
        return context;
    });
    result = unknownTool.invoke(Agent::ToolCall{QStringLiteral("call-other"),
                                                QStringLiteral("instance.other"), QJsonObject()});
    check(result.data.value(QStringLiteral("errorCode")).toString() ==
              QStringLiteral("unsupported_operation"),
          "测试启动：未知工具标 unsupported_operation");

    AgentTestLaunchToolEngine noHost(nullptr, [](QString *problem) {
        if (problem != nullptr) problem->clear();
        AgentToolContext context;
        context.instanceId = QStringLiteral("1.20.1-forge");
        context.sessionId = QStringLiteral("session-1");
        return context;
    });
    result = noHost.invoke(callFor({}));
    check(result.data.value(QStringLiteral("errorCode")).toString() ==
              QStringLiteral("unsupported_operation"),
          "测试启动：宿主未接入标 unsupported_operation");

    AgentTestLaunchToolEngine noInstance(&host, [](QString *problem) {
        if (problem != nullptr) problem->clear();
        return AgentToolContext{};
    });
    result = noInstance.invoke(callFor({}));
    check(result.data.value(QStringLiteral("errorCode")).toString() ==
              QStringLiteral("missing_required_context"),
          "测试启动：未锁定实例标 missing_required_context");

    // 已在运行是可恢复状态：等它结束再交同一个调用。
    result = engine.invoke(call);
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "测试启动：补码用例仍要审批");
    result = engine.resolveApproval(
        result.approval.value(QStringLiteral("approvalId")).toString(), true);
    check(result.status == AgentToolResult::Status::Pending,
          "测试启动：补码用例进入等待");
    result = engine.invoke(call);
    check(result.status == AgentToolResult::Status::Error &&
              result.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("missing_required_context"),
          "测试启动：已在运行标 missing_required_context",
          result.data.value(QStringLiteral("errorCode")).toString());

    deliveredResult = {};
    engine.cancelPending();
    check(host.cancelled && deliveredResult.error.kind == Agent::ErrorKind::Cancelled &&
              !deliveredResult.data.contains(QStringLiteral("errorCode")),
          "测试启动：已取消不带错误码");

    // ---------------------------------------------------------------- M1：合并日志与失败字段
    {
        const QString captured = QStringLiteral(
            "java 进程已启动（PID 1）。\n"
            "[stderr] [19:47:58] [main/ERROR]: boom\n"
            "java.lang.IllegalStateException: broken state\n");
        const QString latest = QStringLiteral(
            "[19:47:52] [main/INFO]: ModLauncher running\n"
            "[19:47:58] [main/ERROR]: boom\n"
            "[19:47:59] [main/INFO]: extra line only in latest\n");
        const QString merged = mergeTestLaunchLog(captured, latest);
        check(merged.contains(QStringLiteral("[stderr]")) &&
                  merged.contains(QStringLiteral("IllegalStateException")) &&
                  merged.contains(QStringLiteral("extra line only in latest")),
              "测试启动：合并日志保留 stderr 与 latest 独有尾部", merged);
        int boomCount = 0;
        for (const QString &line : merged.split(QLatin1Char('\n'))) {
            if (line.trimmed().endsWith(QStringLiteral("[main/ERROR]: boom")) &&
                !line.startsWith(QStringLiteral("[stderr]"))) {
                ++boomCount;
            }
        }
        check(boomCount == 0, "测试启动：latest.log 里与捕获日志重复的行不重复拼接");

        AgentTestLaunchSummary summary;
        summary.ok = false;
        summary.launchId = QStringLiteral("launch-fail");
        summary.problem = QStringLiteral("没有达到里程碑");
        AgentTestLaunchRunResult run;
        run.processStarted = true;
        run.detail = QStringLiteral("java 进程异常退出（退出码 1）。");
        run.logRefs = {QStringLiteral("launch-fail/latest.log")};
        const QString failureLog = QStringLiteral(
            "[Game Error] java.io.UncheckedIOException: java.io.IOException: Invalid paths argument, "
            "contained no existing paths: [C:\\game\\libraries\\net\\minecraft\\client\\1.20.1\\client-1.20.1-srg.jar]\n");
        const AgentDiagnosticProjection::LaunchFailureFindings findings =
            AgentDiagnosticProjection::launchFailureFindings(failureLog);
        run.failureSummary = findings.summary;
        run.failureSignals = findings.failureSignals;
        summary.runs.append(run);
        const QJsonObject json = AgentTestLaunchToolEngine::summaryJson(summary);
        check(json.value(QStringLiteral("failureSummary")).toString().contains(
                  QStringLiteral("Invalid paths argument")),
              "测试启动：顶层 summaryJson 带 failureSummary");
        check(!json.value(QStringLiteral("failureSignals")).toArray().isEmpty(),
              "测试启动：顶层 summaryJson 带 failureSignals");
        const QJsonObject runJson =
            json.value(QStringLiteral("runs")).toArray().first().toObject();
        check(runJson.value(QStringLiteral("failureSummary")).toString() ==
                      run.failureSummary &&
                  !runJson.value(QStringLiteral("failureSignals")).toArray().isEmpty(),
              "测试启动：每个 run 也带 failureSummary/failureSignals");
        const QJsonArray evidence = json.value(QStringLiteral("evidence")).toArray();
        check(!evidence.isEmpty() &&
                  evidence.first().toObject().value(QStringLiteral("excerpt")).toString().contains(
                      QStringLiteral("Invalid paths argument")),
              "测试启动：evidence.excerpt 优先使用 failureSummary");

        // 达到目标里程碑且未崩溃/未超时的一轮，即使日志里有非致命 stderr NPE 也不记成 failureSummary。
        AgentTestLaunchSummary passedSummary;
        passedSummary.ok = true;
        passedSummary.launchId = QStringLiteral("launch-pass");
        AgentTestLaunchRunResult passedRun;
        passedRun.processStarted = true;
        passedRun.milestoneReached = true;
        passedRun.crashed = false;
        passedRun.timedOut = false;
        passedRun.logTail = QStringLiteral(
            "[stderr] java.lang.NullPointerException: in is null\n"
            "[Render thread/INFO]: Created: 1024x1024 textures-atlas\n");
        passedSummary.runs.append(passedRun);
        const QJsonObject passedJson = AgentTestLaunchToolEngine::summaryJson(passedSummary);
        check(passedJson.value(QStringLiteral("failureSummary")).toString().isEmpty() &&
                  passedJson.value(QStringLiteral("failureSignals")).toArray().isEmpty() &&
                  !passedJson.contains(QStringLiteral("logTail")) &&
                  !passedJson.value(QStringLiteral("runs")).toArray().first().toObject()
                       .contains(QStringLiteral("logTail")),
              "测试启动：达标通过的试启动不把非致命 stderr 噪音记成 failureSummary 且省略 logTail",
              passedJson.value(QStringLiteral("failureSummary")).toString());

        // A6：顶层带 nonFatalSignals、preExistingCrashFiles 与 targetSymptomResolved。
        AgentTestLaunchSummary noiseSummary;
        noiseSummary.ok = false;
        noiseSummary.launchId = QStringLiteral("launch-noise");
        AgentTestLaunchRunResult noiseRun;
        noiseRun.processStarted = true;
        noiseRun.milestoneReached = true;
        noiseRun.startupPhase = QStringLiteral("main_menu");
        noiseRun.logTail = QStringLiteral(
            "[12:00:01] [Render thread/ERROR]: Failed to fetch user properties\n"
            "[12:00:02] [main/INFO]: Sound engine started\n");
        noiseRun.preExistingCrashFiles = {QStringLiteral("hs_err_pid71360.log")};
        noiseSummary.runs.append(noiseRun);
        const QJsonObject noiseJson = AgentTestLaunchToolEngine::summaryJson(noiseSummary);
        check(!noiseJson.value(QStringLiteral("nonFatalSignals")).toArray().isEmpty() &&
                  noiseJson.value(QStringLiteral("failureSignals")).toArray().isEmpty() &&
                  noiseJson.value(QStringLiteral("preExistingCrashFiles")).toArray() ==
                      QJsonArray{QStringLiteral("hs_err_pid71360.log")},
              "A6：summaryJson 顶层带非致命信号与跑之前就有的崩溃文件");

        // 症状键还在致命信号里 → targetSymptomResolved=false；换成别的症状键 → true。
        AgentTestLaunchSummary symptomSummary;
        symptomSummary.ok = false;
        symptomSummary.launchId = QStringLiteral("launch-symptom");
        AgentTestLaunchRunResult symptomRun;
        symptomRun.processStarted = true;
        symptomRun.startupPhase = QStringLiteral("main_menu");
        symptomRun.logTail = QStringLiteral(
            "[12:00:01] [main/ERROR] [mixin/]: Mixin apply failed\n"
            "org.spongepowered.asm.mixin.transformer.throwables.MixinApplyError: "
            "examplemod.mixins.json:ExampleMixin\n");
        symptomSummary.runs.append(symptomRun);
        const QJsonObject hitJson = AgentTestLaunchToolEngine::summaryJson(
            symptomSummary, QStringLiteral("MixinApplyError"));
        const QJsonObject goneJson = AgentTestLaunchToolEngine::summaryJson(
            symptomSummary, QStringLiteral("OutOfMemoryError"));
        check(!hitJson.value(QStringLiteral("targetSymptomResolved")).toBool() &&
                  goneJson.value(QStringLiteral("targetSymptomResolved")).toBool(),
              "A6：症状键与致命信号比对决定 targetSymptomResolved");

        // PR1：summaryJson 顶层与 runs[] 带 crashTriggers，顶层带 testAccountMode=offline_dummy；
        // 无日志异常但命中崩溃触发源时 failureSummary 与 tool result summary 透出原因。
        AgentTestLaunchSummary hsErrSummary;
        hsErrSummary.ok = false;
        hsErrSummary.launchId = QStringLiteral("launch-hserr");
        AgentTestLaunchRunResult hsErrRun;
        hsErrRun.processStarted = true;
        hsErrRun.crashed = true;
        hsErrRun.startupPhase = QStringLiteral("exited");
        hsErrRun.detail = QStringLiteral("出现 hs_err_pid 日志。");
        hsErrRun.crashTriggers = {QStringLiteral("new_hs_err_pid")};
        hsErrRun.logTail = QStringLiteral("[12:00:01] [Render thread/INFO]: Sound engine started\n");
        hsErrSummary.runs.append(hsErrRun);
        const QJsonObject hsErrJson = AgentTestLaunchToolEngine::summaryJson(hsErrSummary);
        const QJsonObject hsErrRunJson =
            hsErrJson.value(QStringLiteral("runs")).toArray().first().toObject();
        check(hsErrJson.value(QStringLiteral("testAccountMode")).toString() ==
                  QStringLiteral("offline_dummy") &&
                  hsErrJson.value(QStringLiteral("crashTriggers")).toArray() ==
                      QJsonArray{QStringLiteral("new_hs_err_pid")} &&
                  hsErrRunJson.value(QStringLiteral("crashTriggers")).toArray() ==
                      QJsonArray{QStringLiteral("new_hs_err_pid")} &&
                  hsErrJson.value(QStringLiteral("failureSummary")).toString() ==
                      QStringLiteral("出现 hs_err_pid 日志。") &&
                  hsErrJson.value(QStringLiteral("failureSignals")).toArray().isEmpty() &&
                  hsErrJson.contains(QStringLiteral("logTail")) &&
                  !hsErrRunJson.contains(QStringLiteral("logTail")),
              "PR1/PR3：summaryJson 透出触发详情且仅在顶层保留 logTail（runs[] 不重复）",
              hsErrJson.value(QStringLiteral("failureSummary")).toString());

        result = engine.invoke(call);
        result = engine.resolveApproval(
            result.approval.value(QStringLiteral("approvalId")).toString(), true);
        deliveredResult = {};
        host.completion(hsErrSummary);
        check(deliveredResult.status == AgentToolResult::Status::Error &&
                  deliveredResult.summary == QStringLiteral("出现 hs_err_pid 日志。") &&
                  deliveredResult.data.value(QStringLiteral("crashTriggers")).toArray() ==
                      QJsonArray{QStringLiteral("new_hs_err_pid")} &&
                  deliveredResult.data.value(QStringLiteral("testAccountMode")).toString() ==
                      QStringLiteral("offline_dummy"),
              "PR1：instance.testLaunch 失败摘要透出崩溃触发详情", deliveredResult.summary);
    }
}
