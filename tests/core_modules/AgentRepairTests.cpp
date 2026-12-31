/**
 * @file AgentRepairTests.cpp
 * @brief 修复事务：基线/差异、事务日志、工具审批与异步交付。
 */

#include "Support.hpp"

#include "agent/AgentAutoSafe.hpp"
#include "agent/AgentDiagnosticProjection.hpp"
#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentLaunchHost.hpp"
#include "agent/AgentRepairCases.hpp"
#include "agent/AgentSettings.hpp"
#include "agent/AgentRepairHost.hpp"
#include "agent/AgentRepairToolEngine.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentTestLaunch.hpp"
#include "agent/AgentWorkflow.hpp"
#include "agent/AgentWorkspaceStore.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QUuid>

namespace {

Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-repair");
    call.name = name;
    call.arguments = arguments;
    return call;
}

void writeFile(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (file.open(QIODevice::WriteOnly)) file.write(bytes);
}

class FakeRepairHost final : public AgentRepairHost {
public:
    bool beginTransaction(const QString &instanceId, const QStringList &scopes,
                          const AgentRepairBudgetRequest &budget,
                          const BeginCompletion &done, QString *problem) override {
        Q_UNUSED(problem);
        beginInstance = instanceId;
        beginScopes = scopes;
        beginBudget = budget;
        beginDone = done;
        return true;
    }
    bool finishTransaction(const QString &transactionId, bool commit,
                           const FinishCompletion &done, QString *problem) override {
        Q_UNUSED(problem);
        finishTransactionId = transactionId;
        finishCommit = commit;
        finishDone = done;
        return true;
    }
    /// 预检：默认不接（与产品外的宿主一致），打开后按 `measuredScopeBytes` 回范围大小。
    bool measureTransaction(const QString &instanceId, const QStringList &scopes,
                            qint64 *scopeBytes, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(scopes);
        if (!measureSupported) {
            if (problem != nullptr) *problem = QStringLiteral("宿主不支持预算预检。");
            return false;
        }
        if (scopeBytes != nullptr) *scopeBytes = measuredScopeBytes;
        return true;
    }

    QString beginInstance;
    QStringList beginScopes;
    AgentRepairBudgetRequest beginBudget;
    BeginCompletion beginDone;
    bool measureSupported = false;
    qint64 measuredScopeBytes = 0;
    QString finishTransactionId;
    bool finishCommit = false;
    FinishCompletion finishDone;
};

class FakeLaunchHost final : public AgentLaunchHost {
public:
    bool startTestLaunch(const QString &instanceId, const QString &workspaceId,
                         const AgentTestLaunchOptions &options, const Completion &done,
                         QString *problem) override {
        Q_UNUSED(problem);
        launchInstance = instanceId;
        launchWorkspace = workspaceId;
        launchOptions = options;
        launchDone = done;
        return true;
    }
    void cancelTestLaunch() override {}

    QString launchInstance;
    QString launchWorkspace;
    AgentTestLaunchOptions launchOptions;
    Completion launchDone;
};

AgentToolContext testContext() {
    AgentToolContext context;
    context.instanceId = QStringLiteral("1.20.1-forge");
    context.instanceName = QStringLiteral("测试实例");
    context.sessionId = QStringLiteral("session-repair");
    return context;
}

}  // namespace

void runAgentRepairTests() {
    QTemporaryDir temp;
    check(temp.isValid(), "事务：临时目录可建");
    if (!temp.isValid()) return;

    // ---------- 基线与差异 ----------
    const QString source = temp.filePath(QStringLiteral("source"));
    const QString workspace = temp.filePath(QStringLiteral("workspace"));
    writeFile(source + QStringLiteral("/mods/a.jar"), "a");
    writeFile(source + QStringLiteral("/config/x.json"), "{\"x\":1}");
    writeFile(source + QStringLiteral("/options.txt"), "renderDistance:8\n");
    const QStringList scopes{QStringLiteral("mods"), QStringLiteral("config"),
                             QStringLiteral("options")};
    QString problem;
    const QJsonObject baseline =
        AgentRepairTransactionStore::captureBaseline(source, scopes, &problem);
    check(problem.isEmpty() && baseline.size() == 3, "事务：基线有 3 个文件", problem);

    writeFile(workspace + QStringLiteral("/mods/a.jar"), "changed");
    writeFile(workspace + QStringLiteral("/mods/b.jar"), "new");
    writeFile(workspace + QStringLiteral("/options.txt"), "renderDistance:12\n");
    QDir().remove(workspace + QStringLiteral("/config/x.json"));
    const QList<AgentRepairFileChange> changes =
        AgentRepairTransactionStore::diff(workspace, baseline, scopes, &problem);
    check(problem.isEmpty() && changes.size() == 4, "事务：差异有 4 项", problem);
    int added = 0, modified = 0, deleted = 0;
    for (const auto &change : changes) {
        if (change.kind == AgentRepairFileChange::Kind::Added) ++added;
        if (change.kind == AgentRepairFileChange::Kind::Modified) ++modified;
        if (change.kind == AgentRepairFileChange::Kind::Deleted) ++deleted;
    }
    check(added == 1 && modified == 2 && deleted == 1,
          "事务：新增/修改/删除分类正确");

    // ---------- 事务日志 ----------
    AgentRepairTransactionStore store(temp.filePath(QStringLiteral("transactions")));
    AgentRepairTransactionRecord record;
    record.id = AgentRepairTransactionStore::newId();
    record.instanceId = QStringLiteral("1.20.1-forge");
    record.workspaceId = QStringLiteral("ws-test");
    record.state = QStringLiteral("ready");
    record.scopes = scopes;
    record.baseline = baseline;
    check(store.create(record, &problem), "事务：日志创建", problem);
    AgentRepairTransactionRecord loaded;
    check(store.load(record.id, &loaded, &problem), "事务：日志读取", problem);
    check(loaded.baseline.size() == 3, "事务：基线往返");
    check(store.activeForInstance(record.instanceId, &loaded, &problem),
          "事务：活动事务可查");
    check(store.recordSetting(record.id, QStringLiteral("memory.xmx"), 2048, 4096, &problem),
          "事务：设置增量可记", problem);
    check(store.load(record.id, &loaded, &problem) &&
              loaded.settings.value(QStringLiteral("memory.xmx")).toObject()
                      .value(QStringLiteral("new")).toInt() == 4096,
          "事务：设置增量落盘");
    // 原值读不到（undefined）就没有可回放的旧值：这样的记录提交时只能跳过，拒绝记录。
    QString undefinedProblem;
    // 先调用再拼文案：两个实参之间没有求值顺序，写在一行里读到的是调用前的空串。
    const bool recordedUndefined =
        store.recordSetting(record.id, QStringLiteral("java.autoSelect"),
                            QJsonValue(QJsonValue::Undefined), true, &undefinedProblem);
    check(!recordedUndefined,
          "事务：原值读不到时拒绝记录设置（" + undefinedProblem + "）");
    check(store.load(record.id, &loaded, &problem) &&
              !loaded.settings.contains(QStringLiteral("java.autoSelect")),
          "事务：被拒的设置没有进记录");

    // ---------- 暂存设置盖到验证启动用的那份全局值上 ----------
    {
        EffectiveJavaSettings java;
        java.xmx = 4096;
        java.xms = 1024;
        java.autoMemory = false;
        java.javaPath = QStringLiteral("C:/java/bin/java.exe");
        java.extraJvmArgs = QStringLiteral("-XX:+UseG1GC");
        bool autoSelect = true;
        const QJsonObject staged{
            {QStringLiteral("memory.auto"),
             QJsonObject{{QStringLiteral("old"), false}, {QStringLiteral("new"), true}}},
            {QStringLiteral("memory.xmx"),
             QJsonObject{{QStringLiteral("old"), 4096}, {QStringLiteral("new"), 8192}}},
            {QStringLiteral("memory.xms"),
             QJsonObject{{QStringLiteral("old"), 1024}, {QStringLiteral("new"), 2048}}},
            {QStringLiteral("java.path"),
             QJsonObject{{QStringLiteral("old"), QStringLiteral("C:/java/bin/java.exe")},
                         {QStringLiteral("new"), QStringLiteral("D:/jdk21/bin/java.exe")}}},
            {QStringLiteral("java.autoSelect"),
             QJsonObject{{QStringLiteral("old"), true}, {QStringLiteral("new"), false}}},
            {QStringLiteral("args.extraJvm"),
             QJsonObject{{QStringLiteral("old"), QStringLiteral("-XX:+UseG1GC")},
                         {QStringLiteral("new"), QStringLiteral("-XX:+UseZGC")}}},
            {QStringLiteral("launch.wrapper"),
             QJsonObject{{QStringLiteral("old"), QString()},
                         {QStringLiteral("new"), QStringLiteral("prime-run")}}}};
        const bool applied = applyStagedJavaSettings(staged, &java, &autoSelect);
        check(applied && java.xmx == 8192 && java.xms == 2048 && java.autoMemory &&
                  java.javaPath == QStringLiteral("D:/jdk21/bin/java.exe") &&
                  java.extraJvmArgs == QStringLiteral("-XX:+UseZGC") && !autoSelect &&
                  java.launchWrapper.isEmpty(),
              "验证启动：事务暂存的内存 / Java / JVM 参数盖到全局那一层");

        EffectiveJavaSettings untouched;
        untouched.xmx = 4096;
        bool keepSelect = true;
        const bool none = applyStagedJavaSettings(
            QJsonObject{{QStringLiteral("memory.xmx"),
                         QJsonObject{{QStringLiteral("old"), 4096}}},
                        {QStringLiteral("memory.auto"),
                         QJsonObject{{QStringLiteral("new"), QStringLiteral("yes")}}}},
            &untouched, &keepSelect);
        check(!none && untouched.xmx == 4096 && !untouched.autoMemory && keepSelect,
              "验证启动：缺 new 或类型不对的条目不盖");
    }

    for (const QString &name : {QStringLiteral("repair.begin"), QStringLiteral("repair.diff"),
                                QStringLiteral("repair.verify"), QStringLiteral("repair.finish"),
                                QStringLiteral("repair.recover"), QStringLiteral("repair.status")}) {
        check(!AgentToolRegistry::find(name).name.isEmpty(), "事务：工具已注册 " + name);
    }

    // ---------- 工具：begin 审批/异步 ----------
    FakeRepairHost repairHost;
    FakeLaunchHost launchHost;
    AgentRepairToolEngine engine(&repairHost, &launchHost, [](QString *contextProblem) {
        if (contextProblem != nullptr) contextProblem->clear();
        return testContext();
    });
    AgentToolResult result = engine.invoke(callFor(
        QStringLiteral("repair.begin"),
        QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods"), QStringLiteral("options")}}}));
    check(result.status == AgentToolResult::Status::ApprovalRequired, "事务：begin 先审批");
    const QString beginApproval = result.approval.value(QStringLiteral("approvalId")).toString();
    check(!beginApproval.isEmpty(), "事务：begin 审批 id");
    result = engine.resolveApproval(beginApproval, true);
    check(result.status == AgentToolResult::Status::Pending, "事务：begin 进入等待");
    check(repairHost.beginScopes == QStringList({QStringLiteral("mods"), QStringLiteral("options")}),
          "事务：范围传到宿主");

    bool delivered = false;
    AgentToolResult deliveredResult;
    engine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
        delivered = true;
        deliveredResult = value;
    });
    AgentRepairBeginResult beginResult;
    beginResult.ok = true;
    beginResult.transactionId = QStringLiteral("tx-test");
    beginResult.workspaceId = QStringLiteral("ws-test");
    beginResult.baselineBytes = 42;
    repairHost.beginDone(beginResult);
    check(delivered && deliveredResult.status == AgentToolResult::Status::Ok,
          "事务：begin 结果异步交付");
    check(deliveredResult.data.value(QStringLiteral("workspaceId")).toString() ==
              QStringLiteral("ws-test"),
          "事务：begin 返回工作区 id");

    // ---------- 工具：symptomKey 的空白归一成 _ 再校验 ----------
    {
        // `repair.begin` 的参数先过 schema：带空格的症状键不该整条被拒。
        AgentToolResult beginSpace = engine.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}},
                        {QStringLiteral("symptomKey"),
                         QStringLiteral("java.lang.OutOfMemoryError: Java heap space")}}));
        check(beginSpace.status == AgentToolResult::Status::ApprovalRequired,
              "事务：symptomKey 带空格不再被拒", beginSpace.summary);
        const QString spaceApproval =
            beginSpace.approval.value(QStringLiteral("approvalId")).toString();
        // 事务登记要等 begin 放行之后才存在（已有活动事务会被 begin 闸拦掉）。
        AgentRepairTransactionRecord spaceRecord;
        spaceRecord.id = AgentRepairTransactionStore::newId();
        spaceRecord.instanceId = QStringLiteral("1.20.1-forge");
        spaceRecord.workspaceId = QStringLiteral("ws-space");
        spaceRecord.state = QStringLiteral("preparing");
        AgentRepairTransactionStore spaceStore;
        check(spaceStore.create(spaceRecord, &problem), "事务：症状键夹具创建", problem);
        beginSpace = engine.resolveApproval(spaceApproval, true);
        AgentRepairBeginResult spaceBegin;
        spaceBegin.ok = true;
        spaceBegin.transactionId = spaceRecord.id;
        spaceBegin.workspaceId = spaceRecord.workspaceId;
        repairHost.beginDone(spaceBegin);
        AgentRepairTransactionRecord storedSpace;
        check(spaceStore.load(spaceRecord.id, &storedSpace, &problem) &&
                  storedSpace.symptomKey ==
                      QStringLiteral("java.lang.OutOfMemoryError:_Java_heap_space"),
              "事务：symptomKey 的空白归一成 _ 再校验", storedSpace.symptomKey);
        check(spaceStore.updateState(spaceRecord.id, QStringLiteral("rolled_back"), QString(),
                                     &problem),
              "事务：症状键夹具收尾", problem);
    }

    // ---------- 工具：verify 记录到事务 ----------
    AgentRepairTransactionRecord verifyRecord = record;
    verifyRecord.id = AgentRepairTransactionStore::newId();
    verifyRecord.workspaceId = QStringLiteral("ws-verify");
    verifyRecord.state = QStringLiteral("ready");
    verifyRecord.verification = {};
    check(engine.handles(QStringLiteral("repair.verify")), "事务：verify 工具已注册");
    // 使用默认 store 的根，写一份工具能读到的事务。
    AgentRepairTransactionStore defaultStore;
    check(defaultStore.create(verifyRecord, &problem), "事务：verify 夹具创建", problem);

    delivered = false;
    engine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
        delivered = true;
        deliveredResult = value;
    });
    result = engine.invoke(callFor(QStringLiteral("repair.verify"),
                                   QJsonObject{{QStringLiteral("transactionId"),
                                                verifyRecord.id}}));
    check(result.status == AgentToolResult::Status::Pending, "事务：verify 进入等待");
    check(launchHost.launchWorkspace == QStringLiteral("ws-verify"), "事务：verify 用工作区");
    AgentTestLaunchSummary summary;
    summary.ok = true;
    summary.launchId = QStringLiteral("launch-verify");
    summary.workspaceId = QStringLiteral("ws-verify");
    AgentTestLaunchRunResult run;
    run.milestoneReached = true;
    run.stoppedAfterSettle = true;
    run.startupPhase = QStringLiteral("main_menu");
    summary.runs.append(run);
    launchHost.launchDone(summary);
    check(delivered && deliveredResult.status == AgentToolResult::Status::Ok,
          "事务：verify 结果交付");
    check(defaultStore.load(verifyRecord.id, &loaded, &problem) &&
              loaded.state == QStringLiteral("ready_to_commit"),
          "事务：验证通过后状态 ready_to_commit");

    // ---------- 工具：verify 不接受 world_loaded（缺 quickPlay.world） ----------
    {
        const AgentToolResult worldLoaded = engine.invoke(callFor(
            QStringLiteral("repair.verify"),
            QJsonObject{{QStringLiteral("transactionId"), verifyRecord.id},
                        {QStringLiteral("milestone"), QStringLiteral("world_loaded")}}));
        check(worldLoaded.status == AgentToolResult::Status::Error &&
                  worldLoaded.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments") &&
                  worldLoaded.summary.contains(QStringLiteral("milestone")),
              "事务：repair.verify 的 milestone 拒绝 world_loaded", worldLoaded.summary);
    }

    // ---------- 工具：验证没达标时的错误码（超时 timeout，其余 verification_failed） ----------
    for (const bool timedOut : {false, true}) {
        AgentRepairTransactionRecord codeRecord = record;
        codeRecord.id = AgentRepairTransactionStore::newId();
        codeRecord.workspaceId = QStringLiteral("ws-code");
        codeRecord.state = QStringLiteral("ready");
        codeRecord.verification = {};
        AgentRepairTransactionStore codeStore;
        check(codeStore.create(codeRecord, &problem), "事务：验证码夹具创建", problem);

        FakeRepairHost codeRepairHost;
        FakeLaunchHost codeLaunchHost;
        AgentRepairToolEngine codeEngine(&codeRepairHost, &codeLaunchHost,
                                         [](QString *contextProblem) {
                                             if (contextProblem != nullptr) contextProblem->clear();
                                             return testContext();
                                         });
        bool codeDelivered = false;
        AgentToolResult codeResult;
        codeEngine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
            codeDelivered = true;
            codeResult = value;
        });
        const AgentToolResult start = codeEngine.invoke(
            callFor(QStringLiteral("repair.verify"),
                    QJsonObject{{QStringLiteral("transactionId"), codeRecord.id}}));
        check(start.status == AgentToolResult::Status::Pending, "事务：验证码夹具进入等待");
        AgentTestLaunchSummary failed;
        failed.ok = false;
        failed.launchId = QStringLiteral("launch-code");
        failed.workspaceId = QStringLiteral("ws-code");
        failed.problem = QStringLiteral("没有达到里程碑");
        AgentTestLaunchRunResult failedRun;
        failedRun.processStarted = true;
        failedRun.timedOut = timedOut;
        failedRun.startupPhase = timedOut ? QStringLiteral("timed_out")
                                          : QStringLiteral("main_menu");
        failed.runs.append(failedRun);
        codeLaunchHost.launchDone(failed);
        const QString expected = timedOut ? QStringLiteral("timeout")
                                          : QStringLiteral("verification_failed");
        check(codeDelivered && codeResult.status == AgentToolResult::Status::Error &&
                  codeResult.data.value(QStringLiteral("errorCode")).toString() == expected,
              QStringLiteral("事务：验证没达标时标 %1").arg(expected),
              codeResult.data.value(QStringLiteral("errorCode")).toString());
        check(codeStore.updateState(codeRecord.id, QStringLiteral("rolled_back"), QString(),
                                    &problem),
              "事务：验证码夹具收尾", problem);
    }

    // ---------- A6：验证没过但只剩环境噪音 → verificationOverridable；allowNonFatal 逐次确认后提交 ----------
    {
        AgentRepairTransactionRecord noiseRecord = record;
        noiseRecord.id = AgentRepairTransactionStore::newId();
        noiseRecord.workspaceId = QStringLiteral("ws-noise");
        noiseRecord.state = QStringLiteral("ready");
        noiseRecord.verification = {};
        noiseRecord.symptomKey = QStringLiteral("MixinApplyError");
        AgentRepairTransactionStore noiseStore;
        check(noiseStore.create(noiseRecord, &problem), "A6：噪音夹具创建", problem);

        FakeRepairHost noiseRepairHost;
        FakeLaunchHost noiseLaunchHost;
        AgentRepairToolEngine noiseEngine(&noiseRepairHost, &noiseLaunchHost,
                                          [](QString *contextProblem) {
                                              if (contextProblem != nullptr) contextProblem->clear();
                                              return testContext();
                                          });
        bool noiseDelivered = false;
        AgentToolResult noiseResult;
        noiseEngine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
            noiseDelivered = true;
            noiseResult = value;
        });
        const AgentToolResult noiseStart = noiseEngine.invoke(callFor(
            QStringLiteral("repair.verify"),
            QJsonObject{{QStringLiteral("transactionId"), noiseRecord.id}}));
        check(noiseStart.status == AgentToolResult::Status::Pending, "A6：噪音夹具进入等待");
        AgentTestLaunchSummary noiseSummary;
        noiseSummary.ok = false;
        noiseSummary.launchId = QStringLiteral("launch-noise");
        noiseSummary.workspaceId = QStringLiteral("ws-noise");
        noiseSummary.problem = QStringLiteral("进程在达到观察窗口前退出。");
        AgentTestLaunchRunResult noiseRun;
        noiseRun.processStarted = true;
        noiseRun.milestoneReached = true;
        noiseRun.startupPhase = QStringLiteral("main_menu");
        noiseRun.logTail = QStringLiteral(
            "[12:00:01] [Render thread/ERROR]: Failed to fetch user properties\n"
            "[12:00:02] [main/INFO]: Sound engine started\n");
        noiseSummary.runs.append(noiseRun);
        noiseLaunchHost.launchDone(noiseSummary);
        check(noiseDelivered && noiseResult.status == AgentToolResult::Status::Error &&
                  noiseResult.data.value(QStringLiteral("verificationOverridable")).toBool() &&
                  noiseResult.data.value(QStringLiteral("targetSymptomResolved")).toBool() &&
                  !noiseResult.data.value(QStringLiteral("nonFatalSignals")).toArray().isEmpty(),
              "A6：失败但只剩环境噪音时给 verificationOverridable（状态仍为失败）",
              noiseResult.summary);

        // 不传 allowNonFatal：照旧拒。
        const AgentToolResult refused = noiseEngine.invoke(callFor(
            QStringLiteral("repair.finish"),
            QJsonObject{{QStringLiteral("transactionId"), noiseRecord.id},
                        {QStringLiteral("action"), QStringLiteral("commit")}}));
        check(refused.status == AgentToolResult::Status::Error &&
                  refused.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("transaction_conflict"),
              "A6：没传 allowNonFatal 时提交照旧被拒", refused.summary);

        // 传 allowNonFatal：出一张不归自动放行管的确认卡，放行后宿主收到提交。
        const AgentToolResult asked = noiseEngine.invoke(callFor(
            QStringLiteral("repair.finish"),
            QJsonObject{{QStringLiteral("transactionId"), noiseRecord.id},
                        {QStringLiteral("action"), QStringLiteral("commit")},
                        {QStringLiteral("allowNonFatal"), true}}));
        check(asked.status == AgentToolResult::Status::ApprovalRequired &&
                  asked.approval.value(QStringLiteral("requiresUserConfirm")).toBool(),
              "A6：allowNonFatal 提交出逐次确认卡", asked.summary);
        const AgentToolResult committing = noiseEngine.resolveApproval(
            asked.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(committing.status == AgentToolResult::Status::Pending &&
                  noiseRepairHost.finishCommit &&
                  noiseRepairHost.finishTransactionId == noiseRecord.id,
              "A6：放行后提交传到宿主");
        AgentRepairFinishResult noiseFinish;
        noiseFinish.ok = true;
        noiseFinish.committed = true;
        noiseFinish.transactionId = noiseRecord.id;
        noiseRepairHost.finishDone(noiseFinish);
        check(noiseDelivered && noiseResult.data.value(QStringLiteral("committedWithNonFatal")).toBool(),
              "A6：提交结果标 committedWithNonFatal");
        AgentRepairTransactionRecord stored;
        check(noiseStore.load(noiseRecord.id, &stored, &problem) &&
                  stored.verification.value(QStringLiteral("committedWithNonFatal")).toBool() &&
                  stored.verification.value(QStringLiteral("allowNonFatalCommit")).toBool(),
              "A6：事务记录里留下带非致命信号提交的痕迹", problem);
        check(noiseStore.updateState(noiseRecord.id, QStringLiteral("rolled_back"), QString(),
                                    &problem),
              "A6：噪音夹具收尾", problem);

        // 提交没成：盘上不留「可以绕过验证」的标记，下一次提交仍要重新过闸。
        AgentRepairTransactionRecord failedRecord = record;
        failedRecord.id = AgentRepairTransactionStore::newId();
        failedRecord.workspaceId = QStringLiteral("ws-noise-failed");
        failedRecord.state = QStringLiteral("ready");
        failedRecord.verification = {};
        failedRecord.symptomKey = QStringLiteral("MixinApplyError");
        check(noiseStore.create(failedRecord, &problem), "A6：提交失败夹具创建", problem);
        noiseDelivered = false;
        const AgentToolResult failedVerify = noiseEngine.invoke(callFor(
            QStringLiteral("repair.verify"),
            QJsonObject{{QStringLiteral("transactionId"), failedRecord.id}}));
        check(failedVerify.status == AgentToolResult::Status::Pending, "A6：失败夹具进入等待");
        AgentTestLaunchSummary failedSummary = noiseSummary;
        failedSummary.launchId = QStringLiteral("launch-noise-failed");
        failedSummary.workspaceId = QStringLiteral("ws-noise-failed");
        noiseLaunchHost.launchDone(failedSummary);
        const AgentToolResult failedAsked = noiseEngine.invoke(callFor(
            QStringLiteral("repair.finish"),
            QJsonObject{{QStringLiteral("transactionId"), failedRecord.id},
                        {QStringLiteral("action"), QStringLiteral("commit")},
                        {QStringLiteral("allowNonFatal"), true}}));
        check(failedAsked.status == AgentToolResult::Status::ApprovalRequired,
              "A6：失败夹具的提交出确认卡", failedAsked.summary);
        noiseEngine.resolveApproval(failedAsked.approval.value(QStringLiteral("approvalId")).toString(),
                                    true);
        AgentRepairFinishResult failedFinish;
        failedFinish.ok = false;
        failedFinish.committed = false;
        failedFinish.transactionId = failedRecord.id;
        failedFinish.problem = QStringLiteral("提交失败夹具。");
        noiseRepairHost.finishDone(failedFinish);
        AgentRepairTransactionRecord failedStored;
        check(noiseDelivered && noiseStore.load(failedRecord.id, &failedStored, &problem) &&
                  !failedStored.verification.contains(QStringLiteral("allowNonFatalCommit")) &&
                  !failedStored.verification.value(QStringLiteral("committedWithNonFatal")).toBool(),
              "A6：提交没成时不留 allowNonFatalCommit", problem);
        check(noiseStore.updateState(failedRecord.id, QStringLiteral("rolled_back"), QString(),
                                    &problem),
              "A6：提交失败夹具收尾", problem);
    }

    // ---------- 工具：finish commit 审批 ----------
    delivered = false;
    result = engine.invoke(callFor(QStringLiteral("repair.finish"),
                                   QJsonObject{{QStringLiteral("transactionId"), verifyRecord.id},
                                               {QStringLiteral("action"), QStringLiteral("commit")}}));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "事务：commit 先审批");
    const QString finishApproval = result.approval.value(QStringLiteral("approvalId")).toString();
    result = engine.resolveApproval(finishApproval, true);
    check(result.status == AgentToolResult::Status::Pending, "事务：commit 进入等待");
    check(repairHost.finishCommit && repairHost.finishTransactionId == verifyRecord.id,
          "事务：commit 传到宿主");
    AgentRepairFinishResult finishResult;
    finishResult.ok = true;
    finishResult.committed = true;
    finishResult.transactionId = verifyRecord.id;
    finishResult.changedFiles = {QStringLiteral("mods/a.jar")};
    repairHost.finishDone(finishResult);
    check(delivered && deliveredResult.status == AgentToolResult::Status::Ok,
          "事务：commit 结果交付");
    check(deliveredResult.data.value(QStringLiteral("committed")).toBool(),
          "事务：commit 结果标记已提交");

    // C2-3：提交结果必须带「修复前备份」的 id（模型据此应答「撤销刚才的修复」），
    // summary 也照定稿句说明在哪儿还原。
    {
        delivered = false;
        AgentToolResult commitResult = engine.invoke(
            callFor(QStringLiteral("repair.finish"),
                    QJsonObject{{QStringLiteral("transactionId"), verifyRecord.id},
                                {QStringLiteral("action"), QStringLiteral("commit")}}));
        commitResult = engine.resolveApproval(
            commitResult.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(commitResult.status == AgentToolResult::Status::Pending,
              "C2-3：提交进入等待");
        AgentRepairFinishResult withBackup;
        withBackup.ok = true;
        withBackup.committed = true;
        withBackup.transactionId = verifyRecord.id;
        withBackup.backupIds = {QStringLiteral("backup-c2-3")};
        repairHost.finishDone(withBackup);
        check(delivered && deliveredResult.status == AgentToolResult::Status::Ok,
              "C2-3：带备份的提交结果交付");
        check(deliveredResult.data.value(QStringLiteral("backupIds")).toArray() ==
                      QJsonArray{QStringLiteral("backup-c2-3")} &&
                  deliveredResult.data.value(QStringLiteral("backupId")).toString() ==
                      QStringLiteral("backup-c2-3"),
              "★★ C2-3 提交结果带 backupId（backup.restore 直接用）",
              deliveredResult.summary);
        check(deliveredResult.summary.contains(QStringLiteral("从快照恢复")) &&
                  deliveredResult.summary.contains(QStringLiteral("撤销这次修复")),
              "★ C2-3 提交结果的 summary 照定稿句说明还原位置", deliveredResult.summary);
    }
    // R1：空差异、无设置的提交没有备份，summary 只写「修复已应用。」，不提备份。
    {
        delivered = false;
        AgentToolResult commitResult = engine.invoke(
            callFor(QStringLiteral("repair.finish"),
                    QJsonObject{{QStringLiteral("transactionId"), verifyRecord.id},
                                {QStringLiteral("action"), QStringLiteral("commit")}}));
        commitResult = engine.resolveApproval(
            commitResult.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(commitResult.status == AgentToolResult::Status::Pending,
              "R1：空操作提交进入等待");
        AgentRepairFinishResult noBackup;
        noBackup.ok = true;
        noBackup.committed = true;
        noBackup.transactionId = verifyRecord.id;
        repairHost.finishDone(noBackup);
        check(delivered && deliveredResult.status == AgentToolResult::Status::Ok &&
                  deliveredResult.summary == QStringLiteral("修复已应用。") &&
                  !deliveredResult.data.contains(QStringLiteral("backupId")) &&
                  deliveredResult.data.value(QStringLiteral("backupIds")).toArray().isEmpty(),
              "★★ R1 没有备份的提交只写「修复已应用。」，不提备份", deliveredResult.summary);
    }

    // ---------- 病例库：验证/提交写进本地病例库（默认关闭，打开后才落盘） ----------
    {
        AgentSettings::setRepairCasesEnabled(true);
        AgentRepairCase::Store cases;
        cases.clear(nullptr);

        AgentRepairTransactionRecord caseRecord = record;
        caseRecord.id = AgentRepairTransactionStore::newId();
        caseRecord.workspaceId = QStringLiteral("ws-case");
        caseRecord.state = QStringLiteral("ready");
        caseRecord.verification = {};
        caseRecord.symptomKey = QStringLiteral("crash:java.lang.OutOfMemoryError|rule:heap");
        AgentRepairTransactionStore caseStore;
        check(caseStore.create(caseRecord, &problem), "病例库：事务夹具创建", problem);

        FakeRepairHost caseRepairHost;
        FakeLaunchHost caseLaunchHost;
        AgentRepairToolEngine caseEngine(&caseRepairHost, &caseLaunchHost,
                                         [](QString *contextProblem) {
                                             if (contextProblem != nullptr) contextProblem->clear();
                                             return testContext();
                                         });
        bool caseDelivered = false;
        AgentToolResult caseResult;
        caseEngine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
            caseDelivered = true;
            caseResult = value;
        });
        const AgentToolResult caseVerify = caseEngine.invoke(
            callFor(QStringLiteral("repair.verify"),
                    QJsonObject{{QStringLiteral("transactionId"), caseRecord.id}}));
        check(caseVerify.status == AgentToolResult::Status::Pending, "病例库：验证进入等待");
        AgentTestLaunchSummary caseSummary;
        caseSummary.ok = true;
        caseSummary.launchId = QStringLiteral("launch-case");
        caseSummary.workspaceId = QStringLiteral("ws-case");
        AgentTestLaunchRunResult caseRun;
        caseRun.milestoneReached = true;
        caseSummary.runs.append(caseRun);
        caseLaunchHost.launchDone(caseSummary);
        check(caseDelivered && caseResult.status == AgentToolResult::Status::Ok,
              "病例库：验证通过");
        QList<AgentRepairCase::Case> written = cases.all();
        check(written.size() == 1, "病例库：验证后落盘一条",
              QString::number(written.size()));
        check(!written.isEmpty() && written.constFirst().signature == caseRecord.symptomKey,
              "病例库：症状键来自 repair.begin 的参数");
        check(!written.isEmpty() &&
                  written.constFirst().actions.contains(QStringLiteral("scope:mods")),
              "病例库：动作标签带事务范围");
        check(!written.isEmpty() && written.constFirst().outcome == QStringLiteral("verified"),
              "病例库：验证结果写进病例");

        AgentToolResult commit = caseEngine.invoke(
            callFor(QStringLiteral("repair.finish"),
                    QJsonObject{{QStringLiteral("transactionId"), caseRecord.id},
                                {QStringLiteral("action"), QStringLiteral("commit")}}));
        check(commit.status == AgentToolResult::Status::ApprovalRequired,
              "病例库：提交仍要审批");
        caseEngine.resolveApproval(commit.approval.value(QStringLiteral("approvalId")).toString(),
                                   true);
        AgentRepairFinishResult caseFinish;
        caseFinish.ok = true;
        caseFinish.committed = true;
        caseFinish.transactionId = caseRecord.id;
        caseRepairHost.finishDone(caseFinish);
        written = cases.all();
        check(written.size() == 1 &&
                  written.constFirst().outcome == QStringLiteral("committed"),
              "病例库：提交后结果改成 committed");
        check(written.size() == 1 && written.constFirst().attempts == 1,
              "病例库：提交不重复计一次尝试");

        // 关掉开关：后面的验证不再落盘。
        AgentSettings::setRepairCasesEnabled(false);
        cases.clear(nullptr);
        check(cases.all().isEmpty(), "病例库：清理后为空");
    }

    // ---------- Auto-safe：验证失败自动回滚 ----------
    {
        AgentRepairTransactionRecord autoRecord = record;
        autoRecord.id = AgentRepairTransactionStore::newId();
        autoRecord.workspaceId = QStringLiteral("ws-auto");
        autoRecord.state = QStringLiteral("ready");
        autoRecord.verification = {};
        AgentRepairTransactionStore autoStore;
        check(autoStore.create(autoRecord, &problem), "Auto-safe：自动回滚夹具创建", problem);

        FakeRepairHost autoRepairHost;
        FakeLaunchHost autoLaunchHost;
        AgentRepairToolEngine autoEngine(&autoRepairHost, &autoLaunchHost,
                                         [](QString *contextProblem) {
                                             if (contextProblem != nullptr) contextProblem->clear();
                                             return testContext();
                                         });
        AgentAutoSafe::Authorizer autoSafe;
        autoSafe.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"),
                        QDateTime::currentDateTimeUtc());
        autoEngine.setAutoSafe(&autoSafe);
        bool autoDelivered = false;
        AgentToolResult autoResult;
        autoEngine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
            autoDelivered = true;
            autoResult = value;
        });
        const AgentToolResult verify = autoEngine.invoke(callFor(
            QStringLiteral("repair.verify"),
            QJsonObject{{QStringLiteral("transactionId"), autoRecord.id}}));
        check(verify.status == AgentToolResult::Status::Pending, "Auto-safe：验证进入等待");
        AgentTestLaunchSummary failed;
        failed.ok = false;
        failed.problem = QStringLiteral("没有达到里程碑");
        AgentTestLaunchRunResult crashed;
        crashed.processStarted = true;
        crashed.crashed = true;
        failed.runs.append(crashed);
        autoLaunchHost.launchDone(failed);
        check(autoRepairHost.finishTransactionId == autoRecord.id && !autoRepairHost.finishCommit,
              "Auto-safe：验证失败自动请求回滚");
        AgentRepairFinishResult rolledBack;
        rolledBack.ok = true;
        rolledBack.committed = false;
        rolledBack.transactionId = autoRecord.id;
        autoRepairHost.finishDone(rolledBack);
        check(autoDelivered && autoResult.status == AgentToolResult::Status::Error,
              "Auto-safe：验证失败仍然交付失败结果");
        check(autoResult.data.value(QStringLiteral("autoRollback"))
                  .toObject()
                  .value(QStringLiteral("ok"))
                  .toBool(),
              "Auto-safe：回滚结果并进验证结果");
        check(autoResult.data.value(QStringLiteral("transactionState")).toString() ==
                  QStringLiteral("rolled_back"),
              "Auto-safe：结果里写事务已回滚");
    }

    // ---------- #500：自动回滚期间取消不双发结果 ----------
    {
        AgentRepairTransactionRecord cancelRecord = record;
        cancelRecord.id = AgentRepairTransactionStore::newId();
        cancelRecord.workspaceId = QStringLiteral("ws-auto-cancel");
        cancelRecord.state = QStringLiteral("ready");
        cancelRecord.verification = {};
        AgentRepairTransactionStore cancelStore;
        check(cancelStore.create(cancelRecord, &problem), "#500：自动回滚取消夹具创建", problem);

        FakeRepairHost cancelRepairHost;
        FakeLaunchHost cancelLaunchHost;
        AgentRepairToolEngine cancelEngine(&cancelRepairHost, &cancelLaunchHost,
                                           [](QString *contextProblem) {
                                               if (contextProblem != nullptr) contextProblem->clear();
                                               return testContext();
                                           });
        AgentAutoSafe::Authorizer cancelSafe;
        cancelSafe.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"),
                          QDateTime::currentDateTimeUtc());
        cancelEngine.setAutoSafe(&cancelSafe);
        int deliveries = 0;
        AgentToolResult lastResult;
        cancelEngine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
            ++deliveries;
            lastResult = value;
        });
        const AgentToolResult pending = cancelEngine.invoke(callFor(
            QStringLiteral("repair.verify"),
            QJsonObject{{QStringLiteral("transactionId"), cancelRecord.id}}));
        check(pending.status == AgentToolResult::Status::Pending, "#500：验证进入等待");
        AgentTestLaunchSummary failed;
        failed.ok = false;
        failed.problem = QStringLiteral("没有达到里程碑");
        AgentTestLaunchRunResult crashed;
        crashed.processStarted = true;
        crashed.crashed = true;
        failed.runs.append(crashed);
        cancelLaunchHost.launchDone(failed);
        check(cancelRepairHost.finishTransactionId == cancelRecord.id &&
                  !cancelRepairHost.finishCommit,
              "#500：验证失败自动请求回滚");
        // 回滚在飞时用户取消：不能再对同一 toolCallId 补一条取消结果。
        cancelEngine.cancelPending();
        check(deliveries == 0, "#500：自动回滚期间取消不发第二个结果",
              QString::number(deliveries));
        // 回滚期间也不能再开第二个事务操作。
        const AgentToolResult busy = cancelEngine.invoke(callFor(
            QStringLiteral("repair.verify"),
            QJsonObject{{QStringLiteral("transactionId"), cancelRecord.id}}));
        check(busy.status == AgentToolResult::Status::Error &&
                  busy.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("transaction_conflict"),
              "#500：自动回滚期间拒绝新的事务操作", busy.summary);
        AgentRepairFinishResult rolledBack;
        rolledBack.ok = true;
        rolledBack.committed = false;
        rolledBack.transactionId = cancelRecord.id;
        cancelRepairHost.finishDone(rolledBack);
        check(deliveries == 1 && lastResult.status == AgentToolResult::Status::Error &&
                  lastResult.data.value(QStringLiteral("autoRollback"))
                      .toObject()
                      .value(QStringLiteral("ok"))
                      .toBool(),
              "#500：回滚收尾时交付唯一一条合并结果",
              QStringLiteral("deliveries=%1").arg(deliveries));
    }

    // ---------- 工具：repair.diff 外发策略（非严格自动、严格确认） ----------
    {
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord ws;
        ws.id = AgentWorkspaceStore::newId();
        ws.sourceInstanceId = QStringLiteral("1.20.1-forge");
        ws.versionId = AgentWorkspaceStore::newVersionId(ws.id);
        ws.rootPath = workspaces.workspaceRoot(ws.id);
        ws.status = QStringLiteral("ready");
        check(workspaces.create(ws, &problem), "事务：diff 工作区夹具创建", problem);

        const QString wsVersionDir = ws.rootPath + QStringLiteral("/versions/") + ws.versionId;
        writeFile(wsVersionDir + QStringLiteral("/options.txt"),
                  "password=secret123456\nrenderDistance:12\n");

        AgentRepairTransactionRecord diffRecord;
        diffRecord.id = AgentRepairTransactionStore::newId();
        diffRecord.instanceId = ws.sourceInstanceId;
        diffRecord.workspaceId = ws.id;
        diffRecord.state = QStringLiteral("ready");
        diffRecord.scopes = {QStringLiteral("options")};
        diffRecord.baseline = QJsonObject{};
        AgentRepairTransactionStore diffStore;
        check(diffStore.create(diffRecord, &problem), "事务：diff 事务夹具创建", problem);

        FakeRepairHost diffRepairHost;
        FakeLaunchHost diffLaunchHost;
        AgentRepairToolEngine normalEngine(&diffRepairHost, &diffLaunchHost,
                                           [](QString *contextProblem) {
                                               if (contextProblem != nullptr) contextProblem->clear();
                                               return testContext();
                                           });
        const AgentToolResult normalDiff = normalEngine.invoke(callFor(
            QStringLiteral("repair.diff"),
            QJsonObject{{QStringLiteral("transactionId"), diffRecord.id}}));
        check(normalDiff.status == AgentToolResult::Status::Ok,
              "事务：非严格模式下 repair.diff 直接返回", normalDiff.summary);
        const QJsonArray normalChanges = normalDiff.data.value(QStringLiteral("changes")).toArray();
        check(normalChanges.size() == 1 &&
                  normalChanges.at(0).toObject().value(QStringLiteral("afterPreview")).toString()
                      .contains(QStringLiteral("renderDistance:12")) &&
                  !normalChanges.at(0).toObject().value(QStringLiteral("afterPreview")).toString()
                       .contains(QStringLiteral("secret123456")),
              "事务：repair.diff 返回脱敏后的配置预览");

        AgentRepairToolEngine strictEngine(&diffRepairHost, &diffLaunchHost,
                                           [](QString *contextProblem) {
                                               if (contextProblem != nullptr) contextProblem->clear();
                                               AgentToolContext ctx = testContext();
                                               ctx.strictEgress = true;
                                               return ctx;
                                           });
        const AgentToolResult strictDiff = strictEngine.invoke(callFor(
            QStringLiteral("repair.diff"),
            QJsonObject{{QStringLiteral("transactionId"), diffRecord.id}}));
        check(strictDiff.status == AgentToolResult::Status::ApprovalRequired,
              "事务：严格外发模式下 repair.diff 需确认", strictDiff.summary);
        const AgentToolResult strictApproved = strictEngine.resolveApproval(
            strictDiff.approval.value(QStringLiteral("approvalId")).toString(), true);
        const QJsonArray strictChanges =
            strictApproved.data.value(QStringLiteral("changes")).toArray();
        check(strictApproved.status == AgentToolResult::Status::Ok &&
                  strictChanges.size() == 1 &&
                  strictChanges.at(0).toObject().value(QStringLiteral("afterPreview")).toString()
                      .contains(QStringLiteral("renderDistance:12")) &&
                  !strictChanges.at(0).toObject().value(QStringLiteral("afterPreview")).toString()
                       .contains(QStringLiteral("secret123456")),
              "事务：严格外发模式下 repair.diff 批准后返回脱敏差异", strictApproved.summary);

        workspaces.cleanup(ws.id, nullptr);
    }

    // ---------- C2-3：启动时清旧事务目录里的 `backups/`（30 天前、已结束的） ----------
    {
        QTemporaryDir txRoot;
        AgentRepairTransactionStore store(txRoot.path() + QStringLiteral("/transactions"));
        const auto makeRecord = [&store](const QString &id, const QString &state, int daysAgo) {
            AgentRepairTransactionRecord record;
            record.id = id;
            record.instanceId = QStringLiteral("cleanup-instance");
            record.workspaceId = QStringLiteral("ws-cleanup");
            record.state = state;
            if (!store.create(record, nullptr)) return false;
            // create / save 都会把 updatedAt 刷成现在；这里按需改成 N 天前。
            QFile file(store.recordPath(id));
            if (!file.open(QIODevice::ReadOnly)) return false;
            QJsonObject object = QJsonDocument::fromJson(file.readAll()).object();
            file.close();
            object.insert(QStringLiteral("updatedAt"),
                          QDateTime::currentDateTimeUtc().addDays(-daysAgo).toString(Qt::ISODate));
            QSaveFile out(store.recordPath(id));
            if (!out.open(QIODevice::WriteOnly)) return false;
            out.write(QJsonDocument(object).toJson());
            return out.commit();
        };
        const auto seed = [&store, &txRoot](const QString &id) {
            const QString dir = txRoot.path() + QStringLiteral("/transactions/") + id;
            QDir().mkpath(dir + QStringLiteral("/backups/mods"));
            writeFileAt(dir + QStringLiteral("/backups/mods/a.jar"), "OLD");
            writeFileAt(dir + QStringLiteral("/audit.json"), "{}");
        };
        const QString oldCommitted = AgentRepairTransactionStore::newId();
        const QString oldFailed = AgentRepairTransactionStore::newId();
        const QString recentCommitted = AgentRepairTransactionStore::newId();
        const QString oldActive = AgentRepairTransactionStore::newId();
        check(makeRecord(oldCommitted, QStringLiteral("committed"), 31) &&
                  makeRecord(oldFailed, QStringLiteral("failed"), 40) &&
                  makeRecord(recentCommitted, QStringLiteral("committed"), 5) &&
                  makeRecord(oldActive, QStringLiteral("ready"), 40),
              "清理：四种事务记录都造出来了");
        seed(oldCommitted);
        seed(oldFailed);
        seed(recentCommitted);
        seed(oldActive);
        const QStringList removed = store.pruneOldBackupDirs();
        const auto backupsDir = [&txRoot](const QString &id) {
            return txRoot.path() + QStringLiteral("/transactions/") + id +
                   QStringLiteral("/backups");
        };
        const auto auditFile = [&txRoot](const QString &id) {
            return txRoot.path() + QStringLiteral("/transactions/") + id +
                   QStringLiteral("/audit.json");
        };
        check(removed.size() == 2 && !QFileInfo::exists(backupsDir(oldCommitted)) &&
                  !QFileInfo::exists(backupsDir(oldFailed)) &&
                  QFileInfo::exists(backupsDir(recentCommitted)) &&
                  QFileInfo::exists(backupsDir(oldActive)),
              "★★ 清理：只删 30 天前已结束事务的 backups/，活动事务与近期的不动",
              QString::number(removed.size()));
        check(QFileInfo::exists(auditFile(oldCommitted)) && QFileInfo::exists(auditFile(oldFailed)) &&
                  QFileInfo::exists(store.recordPath(oldCommitted)) &&
                  QFileInfo::exists(store.recordPath(oldFailed)),
              "★ 清理：audit.json 和事务记录都保留");
    }

    // ---------- 预算判定：按实测范围自动批，超自动上限要用户确认，超硬上限不批 ----------
    {
        const AgentRepairBudget::Decision autoGrant =
            AgentRepairBudget::decide(100LL * 1024 * 1024, 0);
        check(autoGrant.ok && autoGrant.grantedBy == QStringLiteral("auto") &&
                  !autoGrant.needsUserConfirm &&
                  autoGrant.grantBytes == AgentRepairBudget::kDefaultBytes,
              "预算：省略 diskBudgetMb 时按实测自动批（不低于 512 MB）");

        const AgentRepairBudget::Decision raised =
            AgentRepairBudget::decide(1024LL * 1024 * 1024, 100);
        check(raised.ok && raised.grantedBy == QStringLiteral("model") &&
                  raised.grantBytes == 1024LL * 1024 * 1024 + 256LL * 1024 * 1024,
              "★ 预算：显式预算小于实测时抬到实测（1 GB 范围要 1280 MB）");

        const AgentRepairBudget::Decision overAuto =
            AgentRepairBudget::decide(100LL * 1024 * 1024, 16384);
        check(overAuto.ok && overAuto.needsUserConfirm &&
                  overAuto.grantedBy == QStringLiteral("user") &&
                  overAuto.grantBytes == 16384LL * 1024 * 1024,
              "预算：批到的预算超过自动上限时要用户确认");

        const AgentRepairBudget::Decision tooBig =
            AgentRepairBudget::decide(40LL * 1024 * 1024 * 1024, 0);
        check(!tooBig.ok && tooBig.errorCode == QStringLiteral("budget_exceeded"),
              "预算：范围超过硬上限不批");
    }

    // ---------- 基线预算：按批到的预算判超限，实测范围大小回给调用方 ----------
    {
        const QString budgetSource = temp.filePath(QStringLiteral("budget-source"));
        writeFile(budgetSource + QStringLiteral("/mods/a.jar"), QByteArray(100, 'a'));
        writeFile(budgetSource + QStringLiteral("/mods/b.jar"), QByteArray(200, 'b'));
        const QStringList budgetScopes{QStringLiteral("mods")};
        QString budgetProblem;
        qint64 measured = 0;
        check(AgentRepairTransactionStore::measureScope(budgetSource, budgetScopes, &measured,
                                                        &budgetProblem) &&
                  measured == 300,
              "基线预算：measureScope 只 stat 不哈希", budgetProblem);
        qint64 captured = 0;
        const QJsonObject overBudget = AgentRepairTransactionStore::captureBaseline(
            budgetSource, budgetScopes, &budgetProblem, 100, &captured);
        // 遍历顺序不保证：超限那一次停在哪一个文件之后不确定，只断言它确实超了并回传了实测值。
        check(overBudget.isEmpty() && !budgetProblem.isEmpty() && captured > 100,
              "★ 基线预算：范围超过预算时拒绝并回实测大小", budgetProblem);
        budgetProblem.clear();
        const QJsonObject withinBudget = AgentRepairTransactionStore::captureBaseline(
            budgetSource, budgetScopes, &budgetProblem, 1024, &captured);
        check(!withinBudget.isEmpty() && budgetProblem.isEmpty() && withinBudget.size() == 2 &&
                  captured == 300,
              "基线预算：预算够时照常记基线", budgetProblem);
    }

    // ---------- 失败事务不占实例：没记下基线的 failed 不挡下一个 repair.begin ----------
    {
        AgentRepairTransactionStore blockStore(temp.filePath(QStringLiteral("block-transactions")));
        AgentRepairTransactionRecord legacy;
        legacy.id = AgentRepairTransactionStore::newId();
        legacy.instanceId = QStringLiteral("legacy-instance");
        legacy.workspaceId = QStringLiteral("ws-legacy");
        legacy.state = QStringLiteral("failed");
        QString blockProblem;
        check(blockStore.create(legacy, &blockProblem), "事务：旧版失败记录创建", blockProblem);
        check(!blockStore.activeForInstance(legacy.instanceId, nullptr, &blockProblem),
              "★ 事务：没记下基线的 failed 不占实例（不必先回滚）");
        legacy.baseline = QJsonObject{{QStringLiteral("mods/a.jar"), QStringLiteral("hash")}};
        check(blockStore.save(legacy, &blockProblem), "事务：失败记录补上基线", blockProblem);
        check(blockStore.activeForInstance(legacy.instanceId, nullptr, &blockProblem),
              "事务：记下基线的 failed 仍占实例");
        check(blockStore.updateState(legacy.id, QStringLiteral("cancelled"), QString(),
                                     &blockProblem),
              "事务：失败记录收尾", blockProblem);
        check(!blockStore.activeForInstance(legacy.instanceId, nullptr, &blockProblem),
              "事务：cancelled 不占实例");
    }

    // ---------- 工具：diskBudgetMb 接线、预算失败归码、超自动上限的卡不自动放行 ----------
    {
        FakeRepairHost budgetHost;
        FakeLaunchHost budgetLaunchHost;
        AgentRepairToolEngine budgetEngine(
            &budgetHost, &budgetLaunchHost, [](QString *contextProblem) {
                if (contextProblem != nullptr) contextProblem->clear();
                AgentToolContext ctx = testContext();
                ctx.instanceId = QStringLiteral("budget-instance");
                return ctx;
            });
        bool budgetDelivered = false;
        AgentToolResult budgetResult;
        budgetEngine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
            budgetDelivered = true;
            budgetResult = value;
        });

        const AgentToolResult zero = budgetEngine.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}},
                        {QStringLiteral("diskBudgetMb"), 0}}));
        check(zero.status == AgentToolResult::Status::Error &&
                  zero.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "预算：diskBudgetMb 低于下限被拒", zero.summary);

        AgentToolResult wired = budgetEngine.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}},
                        {QStringLiteral("diskBudgetMb"), 2048}}));
        check(wired.status == AgentToolResult::Status::ApprovalRequired, "预算：begin 先审批");
        wired = budgetEngine.resolveApproval(
            wired.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(budgetHost.beginBudget.requestedMb == 2048 && !budgetHost.beginBudget.userConfirmed,
              "★★ 预算：diskBudgetMb 真的传到了宿主（以前这个参数是空转的）");
        AgentRepairBeginResult granted;
        granted.ok = true;
        granted.transactionId = QStringLiteral("tx-budget");
        granted.workspaceId = QStringLiteral("ws-budget");
        granted.scopeBytes = 962572667;
        granted.budgetBytes = 2048LL * 1024 * 1024;
        granted.grantedBy = QStringLiteral("model");
        budgetHost.beginDone(granted);
        check(budgetDelivered && budgetResult.status == AgentToolResult::Status::Ok &&
                  budgetResult.data.value(QStringLiteral("budgetBytes")).toDouble() ==
                      double(2048LL * 1024 * 1024) &&
                  budgetResult.data.value(QStringLiteral("grantedBy")).toString() ==
                      QStringLiteral("model"),
              "预算：begin 结果带上批到的预算与来源");

        budgetDelivered = false;
        AgentToolResult refused = budgetEngine.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}}));
        budgetEngine.resolveApproval(
            refused.approval.value(QStringLiteral("approvalId")).toString(), true);
        AgentRepairBeginResult overBudget;
        overBudget.ok = false;
        overBudget.problem = QStringLiteral("事务范围 918 MB 超过本次预算 512 MB。");
        overBudget.errorCode = QStringLiteral("budget_exceeded");
        overBudget.scopeBytes = 962572667;
        budgetHost.beginDone(overBudget);
        check(budgetDelivered && budgetResult.status == AgentToolResult::Status::Error &&
                  budgetResult.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("budget_exceeded"),
              "★★ 预算：begin 失败按 budget_exceeded 归类（不再一律报完整性失败）",
              budgetResult.data.value(QStringLiteral("errorCode")).toString());

        budgetHost.measureSupported = true;
        budgetHost.measuredScopeBytes = 40LL * 1024 * 1024 * 1024;
        const AgentToolResult tooBig = budgetEngine.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}}));
        check(tooBig.status == AgentToolResult::Status::Error &&
                  tooBig.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("budget_exceeded") &&
                  !tooBig.approval.contains(QStringLiteral("approvalId")),
              "★ 预算：范围超过硬上限直接拒，不弹审批卡", tooBig.summary);

        budgetHost.measuredScopeBytes = 12LL * 1024 * 1024 * 1024;
        AgentWorkflow budgetWorkflow;
        budgetWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentCompositeToolEngine budgetComposite;
        budgetComposite.addEngine(&budgetEngine);
        budgetComposite.setWorkflow(&budgetWorkflow);
        budgetComposite.setPermissionMode(AgentPermissionMode::Full);
        const AgentToolResult confirmCard = budgetComposite.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}}));
        const QString confirmId =
            confirmCard.approval.value(QStringLiteral("approvalId")).toString();
        check(confirmCard.status == AgentToolResult::Status::ApprovalRequired &&
                  confirmCard.approval.value(QStringLiteral("budgetRequiresConfirm")).toBool() &&
                  !confirmId.isEmpty(),
              "★★ 预算：超过自动上限的卡不自动放行（完全访问档也留着）", confirmCard.summary);
        check(!budgetComposite.pendingApprovalAllowsNow(confirmId),
              "预算：切档重算也不替用户点预算确认卡");
        budgetComposite.cancelPending();
    }


    // ---------------------------------------------------------------- M1：verify 失败摘要优先给真因
    {
        AgentRepairTransactionRecord failureRecord = record;
        failureRecord.id = AgentRepairTransactionStore::newId();
        failureRecord.workspaceId = QStringLiteral("ws-verify-failure");
        failureRecord.state = QStringLiteral("ready");
        failureRecord.verification = {};
        check(defaultStore.create(failureRecord, &problem),
              "事务：验证失败摘要夹具创建", problem);

        FakeRepairHost failureRepairHost;
        FakeLaunchHost failureLaunchHost;
        AgentRepairToolEngine failureEngine(&failureRepairHost, &failureLaunchHost,
                                            [](QString *contextProblem) {
                                                if (contextProblem != nullptr) contextProblem->clear();
                                                return testContext();
                                            });
        bool failureDelivered = false;
        AgentToolResult failureResult;
        failureEngine.setCompletionSink(
            [&](const Agent::ToolCall &, const AgentToolResult &value) {
                failureDelivered = true;
                failureResult = value;
            });
        const AgentToolResult failureStart = failureEngine.invoke(
            callFor(QStringLiteral("repair.verify"),
                    QJsonObject{{QStringLiteral("transactionId"), failureRecord.id}}));
        check(failureStart.status == AgentToolResult::Status::Pending,
              "事务：验证失败摘要夹具进入等待");
        AgentTestLaunchSummary failed;
        failed.ok = false;
        failed.launchId = QStringLiteral("launch-verify-fail");
        failed.workspaceId = QStringLiteral("ws-verify-failure");
        failed.problem = QStringLiteral("没有达到里程碑");
        AgentTestLaunchRunResult failedRun;
        failedRun.processStarted = true;
        failedRun.startupPhase = QStringLiteral("exited");
        failedRun.logTail = QStringLiteral(
            "[stderr] java.io.UncheckedIOException: java.io.IOException: Invalid paths argument, "
            "contained no existing paths: [C:\\game\\libraries\\net\\minecraft\\client\\client-1.20.1-srg.jar]\n");
        const AgentDiagnosticProjection::LaunchFailureFindings findings =
            AgentDiagnosticProjection::launchFailureFindings(failedRun.logTail);
        failedRun.failureSummary = findings.summary;
        failedRun.failureSignals = findings.failureSignals;
        failed.runs.append(failedRun);
        failureLaunchHost.launchDone(failed);
        check(failureDelivered && failureResult.status == AgentToolResult::Status::Error,
              "事务：验证失败结果交付");
        check(failureResult.summary.contains(QStringLiteral("Invalid paths argument")) &&
                  failureResult.summary.contains(QStringLiteral("client-1.20.1-srg.jar")),
              "事务：verify 失败摘要直接给出核心库缺失真因", failureResult.summary);
        check(failureResult.data.value(QStringLiteral("failureSummary")).toString().contains(
                  QStringLiteral("Invalid paths argument")) &&
                  !failureResult.data.value(QStringLiteral("failureSignals")).toArray().isEmpty() &&
                  failureResult.data.contains(QStringLiteral("logTail")) &&
                  !failureResult.data.value(QStringLiteral("verification")).toObject()
                       .contains(QStringLiteral("logTail")) &&
                  !failureResult.data.value(QStringLiteral("verification")).toObject()
                       .contains(QStringLiteral("evidence")),
              "事务：verify 结果顶层保留 logTail/evidence，嵌套 verification 不再重复携带");
        check(defaultStore.updateState(failureRecord.id, QStringLiteral("rolled_back"), QString(),
                                       &problem),
              "事务：验证失败摘要夹具收尾", problem);
    }
    // ---------- M7：repair.verify 显式保留工作区（keepWorkspaceOnFailure） ----------
    {
        AgentRepairTransactionRecord keepRecord = record;
        keepRecord.id = AgentRepairTransactionStore::newId();
        keepRecord.instanceId = QStringLiteral("keep-instance-") +
                                QUuid::createUuid().toString(QUuid::WithoutBraces);
        keepRecord.workspaceId = QStringLiteral("ws-keep");
        keepRecord.state = QStringLiteral("ready");
        keepRecord.verification = {};
        AgentRepairTransactionStore keepStore;
        check(keepStore.create(keepRecord, &problem), "M7 keepWorkspace：事务夹具创建", problem);

        FakeRepairHost keepRepairHost;
        FakeLaunchHost keepLaunchHost;
        AgentRepairToolEngine keepEngine(&keepRepairHost, &keepLaunchHost,
                                         [](QString *contextProblem) {
                                             if (contextProblem != nullptr) contextProblem->clear();
                                             AgentToolContext ctx = testContext();
                                             ctx.instanceId = QStringLiteral("keep-instance");
                                             return ctx;
                                         });
        AgentAutoSafe::Authorizer keepSafe;
        keepSafe.enable(QStringLiteral("keep-instance"), QStringLiteral("session-keep"),
                        QDateTime::currentDateTimeUtc());
        keepEngine.setAutoSafe(&keepSafe);
        bool keepDelivered = false;
        AgentToolResult keepResult;
        keepEngine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
            keepDelivered = true;
            keepResult = value;
        });
        const AgentToolResult keepVerify = keepEngine.invoke(callFor(
            QStringLiteral("repair.verify"),
            QJsonObject{{QStringLiteral("transactionId"), keepRecord.id},
                        {QStringLiteral("keepWorkspaceOnFailure"), true}}));
        check(keepVerify.status == AgentToolResult::Status::Pending,
              "M7 keepWorkspace：verify 进入等待", keepVerify.summary);
        AgentTestLaunchSummary keepFailed;
        keepFailed.ok = false;
        keepFailed.launchId = QStringLiteral("launch-keep");
        keepFailed.workspaceId = keepRecord.workspaceId;
        keepFailed.problem = QStringLiteral("没有达到里程碑");
        AgentTestLaunchRunResult keepRun;
        keepRun.processStarted = true;
        keepRun.crashed = true;
        keepFailed.runs.append(keepRun);
        keepLaunchHost.launchDone(keepFailed);

        check(keepDelivered && keepResult.status == AgentToolResult::Status::Error &&
                  keepResult.data.value(QStringLiteral("workspaceKept")).toBool() &&
                  keepResult.data.value(QStringLiteral("canContinueRepair")).toBool() &&
                  keepResult.data.value(QStringLiteral("autoRollback")).toObject()
                          .value(QStringLiteral("skipped")).toBool() &&
                  keepResult.data.value(QStringLiteral("autoRollback")).toObject()
                          .value(QStringLiteral("reason")).toString() ==
                      QStringLiteral("keepWorkspaceOnFailure") &&
                  keepResult.data.value(QStringLiteral("transactionState")).toString() ==
                      QStringLiteral("failed"),
              "M7 keepWorkspace：失败结果标 workspaceKept、canContinueRepair 与 skipped 的自动回滚",
              keepResult.summary);
        check(keepRepairHost.finishTransactionId.isEmpty(),
              "M7 keepWorkspace：显式保留工作区时不触发自动回滚",
              keepRepairHost.finishTransactionId);
        AgentRepairTransactionRecord keepStored;
        check(keepStore.load(keepRecord.id, &keepStored, &problem) &&
                  keepStored.state == QStringLiteral("failed"),
              "M7 keepWorkspace：事务状态落 failed", keepStored.state);

        // 保留工作区后可在同一笔事务里再次发起 repair.verify（支持 world_loaded + quickPlay），
        // 二次验证通过后状态转回 ready_to_commit。
        keepDelivered = false;
        const AgentToolResult retryVerify = keepEngine.invoke(callFor(
            QStringLiteral("repair.verify"),
            QJsonObject{{QStringLiteral("transactionId"), keepRecord.id},
                        {QStringLiteral("milestone"), QStringLiteral("world_loaded")},
                        {QStringLiteral("quickPlay"),
                         QJsonObject{{QStringLiteral("world"), QStringLiteral("test-world")}}},
                        {QStringLiteral("keepWorkspaceOnFailure"), true}}));
        check(retryVerify.status == AgentToolResult::Status::Pending,
              "M7 keepWorkspace：failed 事务可在同工作区再次 repair.verify（含 world_loaded + quickPlay）",
              retryVerify.summary);
        AgentTestLaunchSummary keepPassed;
        keepPassed.ok = true;
        keepPassed.launchId = QStringLiteral("launch-keep-pass");
        keepPassed.workspaceId = keepRecord.workspaceId;
        AgentTestLaunchRunResult keepPassRun;
        keepPassRun.processStarted = true;
        keepPassRun.milestoneReached = true;
        keepPassRun.logTail = QStringLiteral("[stderr] java.lang.NullPointerException: in is null\n");
        keepPassed.runs.append(keepPassRun);
        keepLaunchHost.launchDone(keepPassed);
        check(keepDelivered && keepResult.status == AgentToolResult::Status::Ok &&
                  keepResult.data.value(QStringLiteral("failureSummary")).toString().isEmpty() &&
                  !keepResult.data.contains(QStringLiteral("logTail")) &&
                  keepStore.load(keepRecord.id, &keepStored, &problem) &&
                  keepStored.state == QStringLiteral("ready_to_commit"),
              "M7 keepWorkspace：同工作区二次验证通过后转 ready_to_commit 且省略失败摘要与 logTail",
              keepResult.summary);
        check(keepStore.updateState(keepRecord.id, QStringLiteral("failed"), QStringLiteral("reset"),
                                    &problem),
              "M7 keepWorkspace：恢复 failed 以继续验证 rollback", problem);

        // failed 但工作区仍在的事务随后能用 repair.finish(rollback) 收尾。
        keepDelivered = false;
        const AgentToolResult keepRollback = keepEngine.invoke(callFor(
            QStringLiteral("repair.finish"),
            QJsonObject{{QStringLiteral("transactionId"), keepRecord.id},
                        {QStringLiteral("action"), QStringLiteral("rollback")}}));
        check(keepRollback.status == AgentToolResult::Status::Pending &&
                  keepRepairHost.finishTransactionId == keepRecord.id &&
                  !keepRepairHost.finishCommit,
              "M7 keepWorkspace：failed 事务仍可发起 rollback", keepRollback.summary);
        AgentRepairFinishResult keepFinish;
        keepFinish.ok = true;
        keepFinish.committed = false;
        keepFinish.transactionId = keepRecord.id;
        keepRepairHost.finishDone(keepFinish);
        check(keepDelivered && keepResult.status == AgentToolResult::Status::Ok &&
                  keepResult.summary.contains(QStringLiteral("回滚")),
              "M7 keepWorkspace：rollback 收尾成功", keepResult.summary);
        check(keepStore.updateState(keepRecord.id, QStringLiteral("rolled_back"), QString(),
                                    &problem),
              "M7 keepWorkspace：夹具收尾", problem);
    }

    // ---------- 遗留事务：repair.begin 报结构化冲突，repair.recover 认领或收尾 ----------
    {
        AgentRepairTransactionStore orphanStore;
        AgentRepairTransactionRecord orphan;
        orphan.id = AgentRepairTransactionStore::newId();
        orphan.instanceId = QStringLiteral("orphan-instance");
        orphan.workspaceId = QStringLiteral("ws-orphan");
        orphan.state = QStringLiteral("ready");
        orphan.scopes = {QStringLiteral("mods")};
        orphan.sessionId = QStringLiteral("session-old");
        check(orphanStore.create(orphan, &problem), "遗留事务：夹具创建", problem);

        FakeRepairHost orphanHost;
        FakeLaunchHost orphanLaunch;
        AgentRepairToolEngine orphanEngine(&orphanHost, &orphanLaunch,
                                           [](QString *contextProblem) {
                                               if (contextProblem != nullptr) contextProblem->clear();
                                               AgentToolContext context;
                                               context.instanceId = QStringLiteral("orphan-instance");
                                               context.instanceName = QStringLiteral("遗留实例");
                                               context.sessionId = QStringLiteral("session-repair");
                                               return context;
                                           });

        const AgentToolResult conflict = orphanEngine.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}}));
        const QJsonObject active = conflict.data.value(QStringLiteral("activeTransaction")).toObject();
        check(conflict.status == AgentToolResult::Status::Error &&
                  conflict.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("transaction_conflict") &&
                  conflict.data.value(QStringLiteral("suggestedAction")).toString() ==
                      QStringLiteral("repair.recover") &&
                  active.value(QStringLiteral("transactionId")).toString() == orphan.id &&
                  !active.value(QStringLiteral("sameSession")).toBool() &&
                  active.value(QStringLiteral("draft")).toBool(),
              "遗留事务：repair.begin 报结构化冲突并指向 repair.recover", conflict.summary);

        const AgentToolResult adopted = orphanEngine.invoke(callFor(
            QStringLiteral("repair.recover"),
            QJsonObject{{QStringLiteral("transactionId"), orphan.id},
                        {QStringLiteral("action"), QStringLiteral("adopt")}}));
        AgentRepairTransactionRecord adoptedRecord;
        check(adopted.status == AgentToolResult::Status::Ok &&
                  adopted.data.value(QStringLiteral("adopted")).toBool() &&
                  orphanStore.load(orphan.id, &adoptedRecord, &problem) &&
                  adoptedRecord.sessionId == QStringLiteral("session-repair"),
              "遗留事务：adopt 把它绑到当前会话", adopted.summary);

        bool recoveredDelivered = false;
        AgentToolResult recoveredResult;
        orphanEngine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
            recoveredDelivered = true;
            recoveredResult = value;
        });
        const AgentToolResult rolling = orphanEngine.invoke(callFor(
            QStringLiteral("repair.recover"),
            QJsonObject{{QStringLiteral("transactionId"), orphan.id},
                        {QStringLiteral("action"), QStringLiteral("rollback")}}));
        check(rolling.status == AgentToolResult::Status::Pending &&
                  orphanHost.finishTransactionId == orphan.id && !orphanHost.finishCommit,
              "遗留事务：草稿事务的 rollback 交给宿主收尾", rolling.summary);
        AgentRepairFinishResult recovered;
        recovered.ok = true;
        recovered.transactionId = orphan.id;
        orphanHost.finishDone(recovered);
        check(recoveredDelivered && recoveredResult.status == AgentToolResult::Status::Ok &&
                  recoveredResult.data.value(QStringLiteral("recovered")).toBool(),
              "遗留事务：rollback 结果交付", recoveredResult.summary);
        check(orphanStore.updateState(orphan.id, QStringLiteral("rolled_back"), QString(), &problem),
              "遗留事务：夹具收尾", problem);
    }

    // ---------- PR1：未提交事务判定、recover(rollback) 清理 failed、verify 透出 crashTriggers ----------
    {
        AgentRepairTransactionRecord tx;
        tx.id = AgentRepairTransactionStore::newId();
        tx.instanceId = QStringLiteral("pr1-uncommitted-instance");
        tx.workspaceId = QStringLiteral("ws-pr1-uncommitted");
        tx.state = QStringLiteral("ready");
        check(tx.isUncommitted(), "PR1：ready 无备份为未提交");
        tx.state = QStringLiteral("failed");
        check(tx.isUncommitted(), "PR1：failed 无备份为未提交");
        check(!tx.isUncommitted(true), "PR1：failed 有旧备份不算未提交");
        tx.backupPath = QStringLiteral("backup/files");
        check(!tx.isUncommitted(), "PR1：failed 有 backupPath 不算未提交");
        tx.backupPath.clear();
        tx.state = QStringLiteral("committing");
        check(!tx.isUncommitted(), "PR1：committing 不算未提交");
        tx.state = QStringLiteral("committed");
        check(!tx.isUncommitted(), "PR1：committed 不算未提交");
        tx.state = QStringLiteral("rolled_back");
        check(!tx.isUncommitted(), "PR1：rolled_back 不算未提交");

        AgentRepairTransactionStore pr1Store;
        AgentRepairTransactionRecord failedOrphan;
        failedOrphan.id = AgentRepairTransactionStore::newId();
        failedOrphan.instanceId = QStringLiteral("pr1-orphan-instance");
        failedOrphan.workspaceId = QStringLiteral("ws-pr1-orphan");
        failedOrphan.state = QStringLiteral("failed");
        failedOrphan.scopes = {QStringLiteral("mods")};
        failedOrphan.baseline = QJsonObject{{QStringLiteral("mods/a.jar"), QStringLiteral("hash")}};
        failedOrphan.sessionId = QStringLiteral("session-old");
        check(pr1Store.create(failedOrphan, &problem), "PR1：未提交 failed 遗留事务创建", problem);

        FakeRepairHost pr1Host;
        FakeLaunchHost pr1Launch;
        AgentRepairToolEngine pr1Engine(&pr1Host, &pr1Launch, [](QString *contextProblem) {
            if (contextProblem != nullptr) contextProblem->clear();
            AgentToolContext context;
            context.instanceId = QStringLiteral("pr1-orphan-instance");
            context.instanceName = QStringLiteral("PR1 实例");
            context.sessionId = QStringLiteral("session-pr1");
            return context;
        });

        const AgentToolResult conflict = pr1Engine.invoke(callFor(
            QStringLiteral("repair.begin"),
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}}));
        const QJsonObject active = conflict.data.value(QStringLiteral("activeTransaction")).toObject();
        check(conflict.status == AgentToolResult::Status::Error &&
                  conflict.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("transaction_conflict") &&
                  active.value(QStringLiteral("draft")).toBool() &&
                  active.value(QStringLiteral("uncommitted")).toBool(),
              "PR1：未提交 failed 事务在 activeTransaction 中标 draft/uncommitted", conflict.summary);

        bool pr1Delivered = false;
        AgentToolResult pr1Result;
        pr1Engine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
            pr1Delivered = true;
            pr1Result = value;
        });
        const AgentToolResult rolling = pr1Engine.invoke(callFor(
            QStringLiteral("repair.recover"),
            QJsonObject{{QStringLiteral("transactionId"), failedOrphan.id},
                        {QStringLiteral("action"), QStringLiteral("rollback")}}));
        check(rolling.status == AgentToolResult::Status::Pending &&
                  pr1Host.finishTransactionId == failedOrphan.id && !pr1Host.finishCommit,
              "PR1：未提交 failed 事务可直接 repair.recover rollback", rolling.summary);
        AgentRepairFinishResult recovered;
        recovered.ok = true;
        recovered.transactionId = failedOrphan.id;
        pr1Host.finishDone(recovered);
        check(pr1Delivered && pr1Result.status == AgentToolResult::Status::Ok,
              "PR1：未提交 failed 事务 rollback 交付成功");

        // 带 backupPath 或 committing 状态的事务仍拒绝 repair.recover rollback。
        failedOrphan.backupPath = QStringLiteral("backups/tx-backed");
        check(pr1Store.save(failedOrphan, &problem), "PR1：写入 backupPath", problem);
        const AgentToolResult backedRefused = pr1Engine.invoke(callFor(
            QStringLiteral("repair.recover"),
            QJsonObject{{QStringLiteral("transactionId"), failedOrphan.id},
                        {QStringLiteral("action"), QStringLiteral("rollback")}}));
        check(backedRefused.status == AgentToolResult::Status::Error &&
                  backedRefused.data.value(QStringLiteral("suggestedAction")).toString() ==
                      QStringLiteral("repair.finish"),
              "PR1：带 backupPath 的事务仍拒绝 repair.recover rollback", backedRefused.summary);
        failedOrphan.backupPath.clear();
        failedOrphan.state = QStringLiteral("committing");
        check(pr1Store.save(failedOrphan, &problem), "PR1：改 committing", problem);
        const AgentToolResult committingRefused = pr1Engine.invoke(callFor(
            QStringLiteral("repair.recover"),
            QJsonObject{{QStringLiteral("transactionId"), failedOrphan.id},
                        {QStringLiteral("action"), QStringLiteral("rollback")}}));
        check(committingRefused.status == AgentToolResult::Status::Error &&
                  committingRefused.data.value(QStringLiteral("suggestedAction")).toString() ==
                      QStringLiteral("repair.finish"),
              "PR1：committing 事务仍拒绝 repair.recover rollback", committingRefused.summary);
        check(pr1Store.updateState(failedOrphan.id, QStringLiteral("rolled_back"), QString(),
                                   &problem),
              "PR1：遗留夹具收尾", problem);

        // repair.verify 顶层透出 crashTriggers/testAccountMode/preExistingCrashFiles；
        // 真实崩溃时 verificationOverridable 必为 false；纯 MC 26.2 噪音时为 true。
        AgentRepairTransactionRecord verifyTx;
        verifyTx.id = AgentRepairTransactionStore::newId();
        verifyTx.instanceId = QStringLiteral("pr1-orphan-instance");
        verifyTx.workspaceId = QStringLiteral("ws-pr1-verify");
        verifyTx.state = QStringLiteral("ready");
        verifyTx.symptomKey = QStringLiteral("MixinApplyError");
        check(pr1Store.create(verifyTx, &problem), "PR1：verify 夹具创建", problem);

        pr1Delivered = false;
        pr1Engine.invoke(callFor(QStringLiteral("repair.verify"),
                                 QJsonObject{{QStringLiteral("transactionId"), verifyTx.id}}));
        AgentTestLaunchSummary crashSummary;
        crashSummary.ok = false;
        crashSummary.launchId = QStringLiteral("launch-pr1-crash");
        crashSummary.workspaceId = verifyTx.workspaceId;
        AgentTestLaunchRunResult crashRun;
        crashRun.processStarted = true;
        crashRun.milestoneReached = true;
        crashRun.crashed = true;
        crashRun.detail = QStringLiteral("出现 hs_err_pid 日志。");
        crashRun.crashTriggers = {QStringLiteral("new_hs_err_pid")};
        crashRun.preExistingCrashFiles = {QStringLiteral("old_hs_err_pid1.log")};
        crashRun.logTail = QStringLiteral("[12:00:01] [Render thread/INFO]: Sound engine started\n");
        crashSummary.runs.append(crashRun);
        pr1Launch.launchDone(crashSummary);
        check(pr1Delivered && pr1Result.status == AgentToolResult::Status::Error &&
                  !pr1Result.data.value(QStringLiteral("verificationOverridable")).toBool() &&
                  pr1Result.data.value(QStringLiteral("crashTriggers")).toArray() ==
                      QJsonArray{QStringLiteral("new_hs_err_pid")} &&
                  pr1Result.data.value(QStringLiteral("testAccountMode")).toString() ==
                      QStringLiteral("offline_dummy") &&
                  pr1Result.data.value(QStringLiteral("preExistingCrashFiles")).toArray() ==
                      QJsonArray{QStringLiteral("old_hs_err_pid1.log")},
              "PR1：真实崩溃时 verificationOverridable=false 且透出触发源/账号模式/旧崩溃文件",
              pr1Result.summary);

        pr1Delivered = false;
        pr1Engine.invoke(callFor(QStringLiteral("repair.verify"),
                                 QJsonObject{{QStringLiteral("transactionId"), verifyTx.id}}));
        AgentTestLaunchSummary mc262NoiseSummary;
        mc262NoiseSummary.ok = false;
        mc262NoiseSummary.launchId = QStringLiteral("launch-pr1-noise");
        mc262NoiseSummary.workspaceId = verifyTx.workspaceId;
        AgentTestLaunchRunResult mc262NoiseRun;
        mc262NoiseRun.processStarted = true;
        mc262NoiseRun.milestoneReached = true;
        mc262NoiseRun.crashed = false;
        mc262NoiseRun.startupPhase = QStringLiteral("main_menu");
        mc262NoiseRun.logTail = QStringLiteral(
            "[11:00:12] [Render thread/WARN]: Error reading pack metadata, attempting fallback type\n"
            "com.google.gson.JsonParseException: Pack declares support for version newer than 64\n"
            "[11:00:13] [Download-2/INFO]: Could not authorize you against Realms server: "
            "java.lang.RuntimeException: Failed to parse into SignedJWT: 0\n"
            "[11:00:13] [Download-2/ERROR]: Failed to fetch Realms feature flags\n"
            "com.mojang.realmsclient.exception.RealmsServiceException: Realms authentication error\n"
            "[11:00:15] [Render thread/ERROR]: io exception while checking versions: Online mod data expired!\n");
        mc262NoiseSummary.runs.append(mc262NoiseRun);
        pr1Launch.launchDone(mc262NoiseSummary);
        check(pr1Delivered && pr1Result.status == AgentToolResult::Status::Error &&
                  pr1Result.data.value(QStringLiteral("verificationOverridable")).toBool() &&
                  pr1Result.data.value(QStringLiteral("failureSignals")).toArray().isEmpty(),
              "PR1：仅剩 MC 26.2 噪音且无真实崩溃时 verificationOverridable=true",
              pr1Result.summary);
        check(pr1Store.updateState(verifyTx.id, QStringLiteral("rolled_back"), QString(), &problem),
              "PR1：verify 夹具收尾", problem);
    }
}
