/**
 * @file rescue_fixtures.hpp
 * @brief M8 两个端到端回归夹具（CASE-1 旧报告+缺失 Forge 核心库、CASE-2 双平台模组修复闭环）。
 *
 * 供 `tests/acceptance/agent_rescue/main.cpp` 的 `--self-check` 与
 * `tests/core_modules/AgentRescueRegressionTests.cpp` 共用：只用 src/agent 与核心层的
 * 假宿主，不联网、不碰真实用户目录；临时目录由调用方传入，应用数据根与游戏目录在
 * 函数内隔离并在返回前还原。
 */
#pragma once

#include "core_modules/AgentLauncherTestHost.hpp"
#include "fakejar.hpp"

#include "agent/AgentArtifactStore.hpp"
#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentCrashSnapshot.hpp"
#include "agent/AgentDiagnosticProjection.hpp"
#include "agent/AgentExecutionController.hpp"
#include "agent/AgentLauncherTools.hpp"
#include "agent/AgentModHost.hpp"
#include "agent/AgentModToolEngine.hpp"
#include "agent/AgentRepairHost.hpp"
#include "agent/AgentRepairToolEngine.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentTestLaunch.hpp"
#include "agent/AgentWorkflow.hpp"
#include "agent/AgentWorkflowEngine.hpp"
#include "agent/AgentWorkspaceStore.hpp"
#include "diagnose/StartupDiagnosis.hpp"
#include "manage/LaunchHistory.hpp"
#include "manage/VersionIntegrity.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>

#include <functional>

namespace RescueFixtures {

struct Result {
    QStringList failures;
    void expect(bool ok, const QString &what, const QString &detail = QString()) {
        if (!ok) failures.append(detail.isEmpty() ? what
                                                  : what + QStringLiteral("（%1）").arg(detail));
    }
    bool ok() const { return failures.isEmpty(); }
};

inline Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = QStringLiteral("rescue-call-") + name;
    call.name = name;
    call.arguments = arguments;
    return call;
}

inline bool writeBytes(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

inline QByteArray readBytes(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

inline QString sha1Hex(const QByteArray &bytes) {
    return QString::fromLatin1(
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex());
}

inline bool waitFor(const std::function<bool()> &done, int timeoutMs = 8000) {
    QElapsedTimer timer;
    timer.start();
    while (!done() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return done();
}

inline QString approvalIdOf(const AgentToolResult &result) {
    return result.approval.value(QStringLiteral("approvalId")).toString();
}

/// 每个夹具的临时环境：应用数据根、游戏目录、本地数据根都落在 @p root 下，退出还原。
class EnvGuard {
public:
    explicit EnvGuard(const QString &root) {
        if (auto *app = QCoreApplication::instance()) {
            m_app = app;
            m_oldAgent = app->property("wtfml.testAgentDataDir").toString();
            m_oldMinecraftProp = app->property("wtfml.testDefaultMinecraftDir").toString();
            const QString agentDir = QDir(root).filePath(QStringLiteral("agent"));
            const QString minecraftDir = QDir(root).filePath(QStringLiteral("minecraft"));
            QDir().mkpath(agentDir);
            QDir().mkpath(minecraftDir);
            app->setProperty("wtfml.testAgentDataDir", agentDir);
            app->setProperty("wtfml.testDefaultMinecraftDir", minecraftDir);
        }
        m_oldLocal = AppPaths::localDataRootOverride();
        m_oldMinecraft = AppPaths::minecraftDirOverride();
        AppPaths::setLocalDataRootOverride(QDir(root).filePath(QStringLiteral("local")));
        AppPaths::setMinecraftDir(QDir(root).filePath(QStringLiteral("minecraft")));
    }
    ~EnvGuard() {
        AppPaths::setLocalDataRootOverride(m_oldLocal);
        AppPaths::setMinecraftDir(m_oldMinecraft);
        if (m_app != nullptr) {
            m_app->setProperty("wtfml.testAgentDataDir", m_oldAgent);
            m_app->setProperty("wtfml.testDefaultMinecraftDir", m_oldMinecraftProp);
        }
    }
    EnvGuard(const EnvGuard &) = delete;
    EnvGuard &operator=(const EnvGuard &) = delete;

private:
    QCoreApplication *m_app = nullptr;
    QString m_oldAgent;
    QString m_oldMinecraftProp;
    QString m_oldLocal;
    QString m_oldMinecraft;
};

class MinimalRepairHost final : public AgentRepairHost {
public:
    bool beginTransaction(const QString &, const QStringList &, const AgentRepairBudgetRequest &,
                          const BeginCompletion &, QString *problem) override {
        if (problem != nullptr) *problem = QStringLiteral("夹具不开始事务。");
        return false;
    }
    bool finishTransaction(const QString &, bool, const FinishCompletion &,
                           QString *problem) override {
        if (problem != nullptr) *problem = QStringLiteral("夹具不提交事务。");
        return false;
    }
};

class MinimalLaunchHost final : public AgentLaunchHost {
public:
    bool startTestLaunch(const QString &, const QString &workspaceId,
                         const AgentTestLaunchOptions &options, const Completion &done,
                         QString *problem) override {
        Q_UNUSED(problem);
        this->workspaceId = workspaceId;
        this->options = options;
        launchDone = done;
        return true;
    }
    void cancelTestLaunch() override {}

    QString workspaceId;
    AgentTestLaunchOptions options;
    Completion launchDone;

    void completeFailure() {
        const QString log = AgentDiagnosticProjection::scrubLogText(QStringLiteral(
            "[stderr] java.lang.UncheckedIOException: java.io.IOException: Invalid paths argument, "
            "contained no existing paths: "
            "[C:\\game\\libraries\\net\\minecraft\\client\\client-1.20.1-srg.jar]\n"
            "[stderr] \tat net.minecraftforge.fml.loading.FMLLoader.run(FMLLoader.java:1)\n"));
        AgentTestLaunchSummary summary;
        summary.ok = false;
        summary.launchId = QStringLiteral("launch-case1");
        summary.workspaceId = workspaceId;
        summary.problem = QStringLiteral("Invalid paths argument");
        AgentTestLaunchRunResult run;
        run.processStarted = true;
        run.exitCode = 1;
        run.crashed = true;
        run.startupPhase = QStringLiteral("crashed");
        run.detail = QStringLiteral("进程在启动阶段退出");
        run.logTail = log;
        const AgentDiagnosticProjection::LaunchFailureFindings findings =
            AgentDiagnosticProjection::launchFailureFindings(log);
        run.failureSummary = findings.summary;
        run.failureSignals = findings.failureSignals;
        AgentArtifactStore artifacts;
        QString artifactId;
        QString artifactProblem;
        if (!options.sessionId.isEmpty() &&
            artifacts.putModelReadable(options.sessionId, log, &artifactId, &artifactProblem)) {
            run.logArtifactId = artifactId;
        }
        summary.runs.append(run);
        const Completion done = launchDone;
        launchDone = {};
        if (done) done(summary);
    }
};

class CaseModHost final : public AgentModHost {
public:
    QHash<QString, QJsonArray> versionLists;
    QHash<QString, AgentHostModTarget> targets;
    QHash<QString, QByteArray> bodies;
    VersionIntegrity::ProfileReport repairProfile;

    static void queue(const std::function<void()> &work) {
        if (QCoreApplication::instance() != nullptr) {
            QMetaObject::invokeMethod(QCoreApplication::instance(), [work] { work(); },
                                      Qt::QueuedConnection);
        } else {
            work();
        }
    }

    bool lookupModPlatform(const QString &, const QString &, const QString &, const QString &,
                           const QStringList &, const PlatformCompletion &, QString *problem) override {
        if (problem != nullptr) *problem = QStringLiteral("夹具不查询平台。");
        return false;
    }
    bool listModVersions(const QString &, const QString &projectId, const QString &source,
                         int, const VersionListCompletion &done, QString *problem,
                         const QString &gameVersion = QString(),
                         const QString &loader = QString()) override {
        Q_UNUSED(gameVersion);
        Q_UNUSED(loader);
        if (problem != nullptr) problem->clear();
        const QJsonArray list =
            versionLists.value(projectId + QLatin1Char('|') + source);
        queue([done, list] {
            if (done) done(list, QString(), 200);
        });
        return true;
    }
    bool resolveModTarget(const QString &, const QString &projectId, const QString &,
                          const QString &, const QString &source, const ResolveCompletion &done,
                          QString *problem) override {
        if (problem != nullptr) problem->clear();
        AgentHostModTarget target = targets.value(projectId);
        if (target.source.trimmed().isEmpty()) target.source = source;
        const QString failure = target.projectId.isEmpty() ? QStringLiteral("not found") : QString();
        queue([done, target, failure] {
            if (done) done(target, failure);
        });
        return true;
    }
    bool downloadModFile(const AgentHostModTarget &target, const QString &stagingDir,
                         const DownloadCompletion &done, QString *problem) override {
        if (problem != nullptr) problem->clear();
        const QByteArray body = bodies.value(target.fileName);
        const QString path = stagingDir + QLatin1Char('/') + target.fileName;
        const bool ok = writeBytes(path, body);
        DownloadOutcome outcome;
        outcome.ok = ok;
        outcome.stagedPath = path;
        outcome.bytes = body.size();
        outcome.sha1 = sha1Hex(body);
        if (!ok) outcome.problem = QStringLiteral("写入暂存文件失败");
        queue([done, outcome] {
            if (done) done(outcome);
        });
        return true;
    }
    bool repairCoreFiles(const QString &, const QStringList &, const RepairCompletion &done,
                         QString *problem) override {
        if (problem != nullptr) problem->clear();
        RepairOutcome outcome;
        outcome.ok = true;
        outcome.profile = repairProfile;
        if (done) done(outcome);
        return true;
    }
};

class StubWriteEngine final : public AgentToolEngine {
public:
    QList<Agent::ToolCall> calls;
    QJsonArray schemas() const override { return {}; }
    bool handles(const QString &internalName) const override {
        return internalName == QStringLiteral("fs.write") ||
               internalName == QStringLiteral("repair.verify");
    }
    AgentToolResult invoke(const Agent::ToolCall &call) override {
        calls.append(call);
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QStringLiteral("ok");
        result.data = QJsonObject{
            {QStringLiteral("evidence"),
             QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("E1")},
                                    {QStringLiteral("kind"), QStringLiteral("tool")},
                                    {QStringLiteral("source"),
                                     AgentToolRegistry::internalName(call.name)}}}}};
        return result;
    }
    AgentToolResult resolveApproval(const QString &, bool) override { return {}; }
    void cancelPending() override {}
};

inline void runCase1(const QString &root, Result *out) {
    EnvGuard env(root);
    const QString instanceId = QStringLiteral("1.20.1-forge-flat");
    const QString instanceDir = AppPaths::versionDir(instanceId);
    const QString modsDir = instanceDir + QStringLiteral("/mods");
    QDir().mkpath(modsDir);
    QDir().mkpath(instanceDir + QStringLiteral("/crash-reports"));
    QDir().mkpath(instanceDir + QStringLiteral("/logs"));

    // 扁平 Forge profile：只有 universal 一条，client/extra/forge client 三项声明缺失。
    const QJsonObject flatForge{
        {QStringLiteral("id"), instanceId},
        {QStringLiteral("clientVersion"), QStringLiteral("1.20.1")},
        {QStringLiteral("libraries"),
         QJsonArray{QJsonObject{{QStringLiteral("name"),
                                 QStringLiteral("net.minecraftforge:forge:1.20.1-47.3.22:universal")}}}}};
    writeBytes(AppPaths::versionJsonPath(instanceId),
               QJsonDocument(flatForge).toJson(QJsonDocument::Compact));
    const VersionIntegrity::ProfileReport profile = VersionIntegrity::checkLoaderProfile(
        flatForge, instanceId, instanceDir, AppPaths::libraryDir());
    out->expect(!profile.ok && !profile.unknown && profile.declarationMissing() == 3 &&
                    profile.issues.size() == 3,
                QStringLiteral("CASE-1：Forge flat profile 缺 3 项声明"));

    // 工作区日志 7 行；启动器日志记真实 stderr 失败行。
    QStringList workspaceLines;
    for (int i = 1; i <= 7; ++i) {
        workspaceLines.append(QStringLiteral("[12:00:0%1] [main/INFO]: workspace line %1").arg(i));
    }
    const QString workspaceLog = instanceDir + QStringLiteral("/logs/latest.log");
    writeBytes(workspaceLog, workspaceLines.join(QLatin1Char('\n')).toUtf8());
    const QString launcherLog = AppPaths::minecraftDir() + QStringLiteral("/logs/wtfml.log");
    writeBytes(launcherLog,
               QByteArrayLiteral("[12:00:00] [main/ERROR]: Invalid paths argument, contained no existing paths: "
                                 "[C:\\game\\libraries\\net\\minecraftforge\\forge\\1.20.1-47.3.22\\forge-1.20.1-47.3.22-client.jar, "
                                 "C:\\game\\libraries\\net\\minecraft\\client\\1.20.1-20230612.114412\\client-1.20.1-20230612.114412-srg.jar, "
                                 "C:\\game\\libraries\\net\\minecraft\\client\\1.20.1-20230612.114412\\client-1.20.1-20230612.114412-extra.jar]\n"));

    const QString reportPath =
        instanceDir + QStringLiteral("/crash-reports/crash-2026-12-14_17.06.49-fml.txt");
    writeBytes(reportPath,
               QByteArrayLiteral("---- Minecraft Crash Report ----\n"
                                 "Description: Mod loading error\n"
                                 "java.lang.RuntimeException: old mod loading failure\n"));
    AgentHostCrashReport oldReport;
    oldReport.fileName = QStringLiteral("crash-2026-12-14_17.06.49-fml.txt");
    oldReport.path = reportPath;
    oldReport.label = QStringLiteral("crash-reports/crash-2026-12-14_17.06.49-fml.txt");
    oldReport.modifiedAt =
        QDateTime::fromString(QStringLiteral("2026-12-14T17:06:49Z"), Qt::ISODate);
    oldReport.bytes = QFileInfo(reportPath).size();

    LaunchHistory::Record recent;
    recent.instanceId = instanceId;
    recent.instanceName = QStringLiteral("旧报告 Forge 实例");
    recent.startedAt =
        QDateTime::fromString(QStringLiteral("2026-12-15T10:00:00Z"), Qt::ISODate);
    recent.result = LaunchHistory::Result::Crash;
    recent.exitCode = 1;
    out->expect(LaunchHistory::save(LaunchHistory::historyPath(), {recent}),
                QStringLiteral("CASE-1：写入最近的启动记录"));

    AgentLauncherTestHost host;
    AgentDiagnosticProjection::InstanceFacts facts;
    facts.instanceId = instanceId;
    facts.instanceName = QStringLiteral("旧报告 Forge 实例");
    facts.minecraftVersion = QStringLiteral("1.20.1");
    facts.minecraftVersionSource = QStringLiteral("meta");
    facts.loaderName = QStringLiteral("Forge");
    facts.loaderVersion = QStringLiteral("47.3.22");
    host.instances.append(facts);
    host.logPath = workspaceLog;
    host.launcherLogPath = launcherLog;
    host.crashEntries.append(oldReport);
    host.exitFacts = GameExitDiagnosis::Facts{};
    host.exitFacts.crashed = true;
    host.exitFacts.exitCode = 1;
    host.exitFacts.exitCodeKnown = true;
    host.useIntegrityReport = true;
    host.integrityReport = VersionIntegrity::Report{};
    host.integrityReport.checked = 10;
    host.integrityReport.profile = profile;

    StartupDiagnosis::Inputs startupInputs;
    startupInputs.instanceName = facts.instanceName;
    startupInputs.versionId = instanceId;
    startupInputs.gameVersion = QStringLiteral("1.20.1");
    startupInputs.loaderName = QStringLiteral("Forge");
    startupInputs.loaderVersion = QStringLiteral("47.3.22");
    startupInputs.modsDir = modsDir;
    startupInputs.logPath = launcherLog;
    startupInputs.crashDir = instanceDir + QStringLiteral("/crash-reports");
    startupInputs.versionDir = instanceDir;
    startupInputs.librariesDir = AppPaths::libraryDir();
    startupInputs.runtimeVersionJson = flatForge;
    const StartupDiagnosis::Report startupReport = StartupDiagnosis::analyze(startupInputs);
    bool sawStartupProfile = false;
    for (const StartupDiagnosis::Finding &finding : startupReport.findings) {
        if (finding.code == QStringLiteral("startup-profile") &&
            finding.severity == StartupDiagnosis::Severity::Problem) {
            sawStartupProfile = true;
        }
    }
    out->expect(sawStartupProfile && startupReport.problems >= 1,
                QStringLiteral("CASE-1：diagnostics.startup 报 profile 缺声明"));
    host.startupReport = startupReport;

    AgentToolContext context;
    context.sessionId = QStringLiteral("rescue-case1-session");
    context.instanceId = instanceId;
    context.instanceName = facts.instanceName;
    context.rootPath = instanceDir;
    const auto provider = [context](QString *) { return context; };
    AgentLauncherTools launcher(&host, provider);

    const AgentToolResult snapshot =
        launcher.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
    QStringList staleReasons;
    for (const QJsonValue &value :
         snapshot.data.value(QStringLiteral("staleReasons")).toArray()) {
        staleReasons.append(value.toString());
    }
    bool sawLoaderRule = false;
    for (const QJsonValue &value :
         snapshot.data.value(QStringLiteral("matchedRules")).toArray()) {
        if (value.toString() == QStringLiteral("LOADER_LIBRARIES_MISSING")) sawLoaderRule = true;
    }
    const QJsonObject latestLaunch =
        snapshot.data.value(QStringLiteral("latestLaunch")).toObject();
    out->expect(snapshot.status == AgentToolResult::Status::Ok &&
                    snapshot.data.value(QStringLiteral("staleCrashReport")).toBool() &&
                    staleReasons.contains(QStringLiteral("latest_launch_newer_than_report")),
                QStringLiteral("CASE-1：旧崩溃报告被标 staleCrashReport"));
    out->expect(sawLoaderRule &&
                    !snapshot.data.value(QStringLiteral("crash")).toObject()
                         .value(QStringLiteral("missingPaths")).toArray().isEmpty(),
                QStringLiteral("CASE-1：命中 LOADER_LIBRARIES_MISSING 且 missingPaths 非空"));
    out->expect(latestLaunch.value(QStringLiteral("exitCodeKnown")).toBool() &&
                    latestLaunch.value(QStringLiteral("exitCode")).toInt() == 1 &&
                    latestLaunch.value(QStringLiteral("logSource")).toString() ==
                        QStringLiteral("launcher"),
                QStringLiteral("CASE-1：latestLaunch 带退出码与启动器日志来源"));

    const AgentToolResult crashDiag =
        launcher.invoke(callFor(QStringLiteral("diagnostics.crash")));
    out->expect(crashDiag.status == AgentToolResult::Status::Ok &&
                    crashDiag.data.value(QStringLiteral("exitCodeKnown")).toBool() &&
                    crashDiag.data.value(QStringLiteral("exitCode")).toInt() == 1 &&
                    crashDiag.summary.contains(QStringLiteral("崩溃退出")),
                QStringLiteral("CASE-1：diagnostics.crash 退出码字段符合契约（%1）")
                    .arg(crashDiag.summary));

    const AgentToolResult integrity =
        launcher.invoke(callFor(QStringLiteral("instance.integrity")));
    out->expect(integrity.status == AgentToolResult::Status::Ok &&
                    !integrity.data.value(QStringLiteral("profile")).toObject()
                         .value(QStringLiteral("ok")).toBool() &&
                    integrity.data.value(QStringLiteral("profile")).toObject()
                            .value(QStringLiteral("issues")).toArray().size() == 3 &&
                    integrity.summary.contains(QStringLiteral("profile")),
                QStringLiteral("CASE-1：instance.integrity 报 profile 缺声明"),
                integrity.summary);

    const AgentToolResult startup =
        launcher.invoke(callFor(QStringLiteral("diagnostics.startup")));
    out->expect(startup.status == AgentToolResult::Status::Ok &&
                    QString::fromUtf8(QJsonDocument(startup.data).toJson(QJsonDocument::Compact))
                        .contains(QStringLiteral("startup-profile")) &&
                    startup.data.value(QStringLiteral("problems")).toInt() >= 1,
                QStringLiteral("CASE-1：diagnostics.startup 输出 startup-profile"),
                startup.summary);

    // repair.verify 失败：failureSummary/signals 与 artifact 都带 Invalid paths argument / stderr。
    AgentRepairTransactionStore transactions;
    AgentRepairTransactionRecord verifyRecord;
    verifyRecord.id = AgentRepairTransactionStore::newId();
    verifyRecord.instanceId = instanceId;
    verifyRecord.workspaceId = QStringLiteral("ws-rescue-case1");
    verifyRecord.state = QStringLiteral("ready");
    out->expect(transactions.create(verifyRecord, nullptr),
                QStringLiteral("CASE-1：验证事务夹具创建"));
    MinimalRepairHost repairHost;
    MinimalLaunchHost launchHost;
    AgentRepairToolEngine repairEngine(&repairHost, &launchHost, provider);
    bool delivered = false;
    AgentToolResult verifyResult;
    repairEngine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
        delivered = true;
        verifyResult = value;
    });
    const AgentToolResult verifyStart = repairEngine.invoke(callFor(
        QStringLiteral("repair.verify"),
        QJsonObject{{QStringLiteral("transactionId"), verifyRecord.id}}));
    out->expect(verifyStart.status == AgentToolResult::Status::Pending &&
                    static_cast<bool>(launchHost.launchDone),
                QStringLiteral("CASE-1：repair.verify 进入等待"));
    launchHost.completeFailure();
    out->expect(delivered && verifyResult.status == AgentToolResult::Status::Error &&
                    verifyResult.summary.contains(QStringLiteral("Invalid paths argument")) &&
                    verifyResult.data.value(QStringLiteral("failureSummary")).toString().contains(
                        QStringLiteral("Invalid paths argument")) &&
                    !verifyResult.data.value(QStringLiteral("failureSignals")).toArray().isEmpty(),
                QStringLiteral("CASE-1：repair.verify 失败摘要含 Invalid paths argument"),
                verifyResult.summary);
    const QString artifactId =
        verifyResult.data.value(QStringLiteral("logArtifactId")).toString();
    QString artifactContent;
    QString artifactProblem;
    int artifactNext = -1;
    AgentArtifactStore artifactStore;
    const bool artifactReadable =
        !artifactId.isEmpty() &&
        artifactStore.readModel(context.sessionId, artifactId, 0, 65536, &artifactContent,
                                &artifactProblem, &artifactNext);
    out->expect(artifactReadable &&
                    artifactContent.contains(QStringLiteral("[stderr]")) &&
                    artifactContent.contains(QStringLiteral("Invalid paths argument")),
                QStringLiteral("CASE-1：repair.verify 日志 artifact 含 stderr 与真因"));
    transactions.updateState(verifyRecord.id, QStringLiteral("rolled_back"), QString(), nullptr);

    // instance.repairCore 空变更时不能摘要“修复完成”。
    CaseModHost modHost;
    modHost.repairProfile = profile;
    AgentModToolEngine modEngine(&host, &modHost, provider, nullptr);
    bool repairDelivered = false;
    AgentToolResult repairResult;
    modEngine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
        repairDelivered = true;
        repairResult = value;
    });
    const AgentToolResult repairAsk =
        modEngine.invoke(callFor(QStringLiteral("instance.repairCore")));
    out->expect(repairAsk.status == AgentToolResult::Status::ApprovalRequired,
                QStringLiteral("CASE-1：instance.repairCore 每次审批"));
    modEngine.resolveApproval(approvalIdOf(repairAsk), true);
    out->expect(repairDelivered && repairResult.status == AgentToolResult::Status::Ok &&
                    repairResult.data.value(QStringLiteral("changedFiles")).toArray().isEmpty() &&
                    repairResult.data.value(QStringLiteral("profile")).toObject()
                            .value(QStringLiteral("issues")).toArray().size() == 3 &&
                    repairResult.summary.contains(QStringLiteral("未发现可补的文件")) &&
                    repairResult.summary.contains(QStringLiteral("3 项声明缺失")) &&
                    !repairResult.summary.contains(QStringLiteral("修复完成")),
                QStringLiteral("CASE-1：repairCore 空变更摘要不写修复完成"),
                repairResult.summary);
}

inline void runCase2(const QString &root, Result *out) {
    EnvGuard env(root);
    const QString instanceId = QStringLiteral("1.20.1-fabric-case2");
    const QString instanceDir = AppPaths::versionDir(instanceId);
    const QString instanceMods = instanceDir + QStringLiteral("/mods");
    QDir().mkpath(instanceMods);
    QDir().mkpath(instanceDir + QStringLiteral("/logs"));

    QTemporaryDir jarScratch;
    out->expect(jarScratch.isValid(), QStringLiteral("CASE-2：临时 JAR 目录可建"));
    const auto makeJarAndBytes = [&](const QString &fileName, const QString &json,
                                     QByteArray *bytesOut) {
        const QString path = jarScratch.filePath(fileName);
        const bool made = makeFakeJar(
            path, {{QStringLiteral("fabric.mod.json"), json.toUtf8()}});
        if (!made) return false;
        *bytesOut = readBytes(path);
        return !bytesOut->isEmpty();
    };
    QByteArray fluidiumBytes;
    QByteArray oldEmfBytes;
    QByteArray oldEtfBytes;
    QByteArray emfBytes;
    QByteArray etfBytes;
    QByteArray dupBytes;
    const bool jarsOk =
        makeJarAndBytes(QStringLiteral("fluidium-1.0.jar"),
                        QString::fromUtf8(R"({"id":"fluidium","version":"1.0.0","depends":{"minecraft":">=1.20","duplicationless":">=1.1.5"}})"),
                        &fluidiumBytes) &&
        makeJarAndBytes(QStringLiteral("emf-3.2.1.jar"),
                        QString::fromUtf8(R"({"id":"entity_model_features","version":"3.2.1"})"),
                        &oldEmfBytes) &&
        makeJarAndBytes(QStringLiteral("etf-7.1.0.jar"),
                        QString::fromUtf8(R"({"id":"entity_texture_features","version":"7.1.0"})"),
                        &oldEtfBytes) &&
        makeJarAndBytes(QStringLiteral("emf-3.2.2.jar"),
                        QString::fromUtf8(R"({"id":"entity_model_features","version":"3.2.2"})"),
                        &emfBytes) &&
        makeJarAndBytes(QStringLiteral("etf-7.2.9.jar"),
                        QString::fromUtf8(R"({"id":"entity_texture_features","version":"7.2.9"})"),
                        &etfBytes) &&
        makeJarAndBytes(QStringLiteral("duplicationless-1.1.6.jar"),
                        QString::fromUtf8(R"({"id":"duplicationless","version":"1.1.6"})"),
                        &dupBytes);
    out->expect(jarsOk, QStringLiteral("CASE-2：造出全部测试 JAR"));
    if (!jarsOk) return;
    writeBytes(instanceMods + QStringLiteral("/fluidium-1.0.jar"), fluidiumBytes);
    writeBytes(instanceMods + QStringLiteral("/emf-3.2.1.jar"), oldEmfBytes);
    writeBytes(instanceMods + QStringLiteral("/etf-7.1.0.jar"), oldEtfBytes);

    AgentLauncherTestHost host;
    AgentDiagnosticProjection::InstanceFacts facts;
    facts.instanceId = instanceId;
    facts.instanceName = QStringLiteral("双平台闭环实例");
    facts.minecraftVersion = QStringLiteral("1.20.1");
    facts.minecraftVersionSource = QStringLiteral("meta");
    facts.loaderName = QStringLiteral("Fabric");
    facts.loaderVersion = QStringLiteral("0.15.11");
    facts.usedJavaMajor = 17;
    host.instances.append(facts);
    host.modsPath = instanceMods;
    const auto addModEntry = [&host](const QString &fileName, qint64 bytes) {
        AgentHostModEntry entry;
        entry.fileName = fileName;
        entry.enabled = true;
        entry.bytes = bytes;
        entry.path = host.modsPath + QLatin1Char('/') + fileName;
        host.modEntries.append(entry);
    };
    addModEntry(QStringLiteral("fluidium-1.0.jar"), fluidiumBytes.size());
    addModEntry(QStringLiteral("emf-3.2.1.jar"), oldEmfBytes.size());
    addModEntry(QStringLiteral("etf-7.1.0.jar"), oldEtfBytes.size());

    AgentToolContext context;
    context.sessionId = QStringLiteral("rescue-case2-session");
    context.instanceId = instanceId;
    context.instanceName = facts.instanceName;
    context.rootPath = instanceDir;
    const auto provider = [context](QString *) { return context; };

    // resources.search 不传 source：两源都搜并合并，CurseForge-only 的 duplicationless 返回。
    AgentHostResourceHit emfHit;
    emfHit.source = QStringLiteral("modrinth");
    emfHit.projectId = QStringLiteral("proj-emf");
    emfHit.title = QStringLiteral("Entity Model Features");
    emfHit.downloads = 400;
    emfHit.installedKnown = true;
    emfHit.installed = true;
    AgentHostResourceHit etfHit = emfHit;
    etfHit.projectId = QStringLiteral("proj-etf");
    etfHit.title = QStringLiteral("Entity Texture Features");
    etfHit.downloads = 300;
    AgentHostResourceHit moonlightHit = emfHit;
    moonlightHit.projectId = QStringLiteral("proj-moonlight");
    moonlightHit.title = QStringLiteral("Moonlight Library");
    moonlightHit.downloads = 200;
    AgentHostResourceHit dupHit;
    dupHit.source = QStringLiteral("curseforge");
    dupHit.projectId = QStringLiteral("1380105");
    dupHit.title = QStringLiteral("Duplicationless");
    dupHit.summary = QStringLiteral("CurseForge only");
    dupHit.downloads = 100;
    AgentHostResourceSearchResult mr;
    mr.ok = true;
    mr.hits = {emfHit, etfHit, moonlightHit};
    AgentHostResourceSearchResult cf;
    cf.ok = true;
    cf.hits = {dupHit};
    host.resourceSearchBySource.insert(QStringLiteral("modrinth"), mr);
    host.resourceSearchBySource.insert(QStringLiteral("curseforge"), cf);
    AgentToolContext searchContext = context;
    searchContext.permissionMode = AgentPermissionMode::Auto;
    AgentLauncherTools searchTools(&host, [searchContext](QString *) { return searchContext; });
    AgentToolResult searchDelivered;
    bool searchGot = false;
    searchTools.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
        searchDelivered = value;
        searchGot = true;
    });
    searchTools.invoke(callFor(QStringLiteral("resources.search"),
                               QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                                           {QStringLiteral("query"), QStringLiteral("entity")}}));
    bool sawCfRow = false;
    for (const QJsonValue &value :
         searchDelivered.data.value(QStringLiteral("results")).toArray()) {
        const QJsonObject row = value.toObject();
        if (row.value(QStringLiteral("source")).toString() == QStringLiteral("curseforge") &&
            row.value(QStringLiteral("projectId")).toString() == QStringLiteral("1380105")) {
            sawCfRow = true;
        }
    }
    out->expect(searchGot && searchDelivered.status == AgentToolResult::Status::Ok && sawCfRow &&
                    searchDelivered.data.value(QStringLiteral("searchedSources")).toArray() ==
                        QJsonArray{QStringLiteral("modrinth"), QStringLiteral("curseforge")},
                QStringLiteral("CASE-2：resources.search 不传 source 合并两源并返回 CF 结果"),
                searchDelivered.summary);

    // 模组平台假响应：duplicationless 只在 CurseForge，EMF/ETF/moonlight 在 Modrinth。
    CaseModHost modHost;
    auto versionObject = [](const QString &versionId, const QString &versionNumber,
                            const QJsonArray &dependencies = {}) {
        return QJsonObject{
            {QStringLiteral("versionId"), versionId},
            {QStringLiteral("versionNumber"), versionNumber},
            {QStringLiteral("versionType"), QStringLiteral("release")},
            {QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("1.20.1")}},
            {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
            {QStringLiteral("dependencies"), dependencies}};
    };
    const QJsonArray emfDep{QJsonObject{
        {QStringLiteral("projectId"), QStringLiteral("proj-etf")},
        {QStringLiteral("dependencyType"), QStringLiteral("required")}}};
    modHost.versionLists.insert(
        QStringLiteral("proj-emf|modrinth"),
        QJsonArray{versionObject(QStringLiteral("ver-emf-322"), QStringLiteral("3.2.2"), emfDep)});
    modHost.versionLists.insert(
        QStringLiteral("proj-etf|modrinth"),
        QJsonArray{versionObject(QStringLiteral("ver-etf-729"), QStringLiteral("7.2.9"))});
    modHost.versionLists.insert(
        QStringLiteral("proj-moonlight|modrinth"),
        QJsonArray{versionObject(QStringLiteral("ver-moon-1"), QStringLiteral("1.0.0"))});
    modHost.versionLists.insert(
        QStringLiteral("1380105|curseforge"),
        QJsonArray{versionObject(QStringLiteral("ver-dup-116"), QStringLiteral("1.1.6"))});

    AgentHostModTarget emfTarget;
    emfTarget.projectId = QStringLiteral("proj-emf");
    emfTarget.versionId = QStringLiteral("ver-emf-322");
    emfTarget.versionNumber = QStringLiteral("3.2.2");
    emfTarget.modId = QStringLiteral("entity_model_features");
    emfTarget.fileName = QStringLiteral("emf-3.2.2.jar");
    emfTarget.sha1 = sha1Hex(emfBytes);
    emfTarget.size = emfBytes.size();
    emfTarget.source = QStringLiteral("modrinth");
    emfTarget.requiredProjectIds = QStringList{QStringLiteral("proj-etf")};
    AgentHostModTarget etfTarget;
    etfTarget.projectId = QStringLiteral("proj-etf");
    etfTarget.versionId = QStringLiteral("ver-etf-729");
    etfTarget.versionNumber = QStringLiteral("7.2.9");
    etfTarget.modId = QStringLiteral("entity_texture_features");
    etfTarget.fileName = QStringLiteral("etf-7.2.9.jar");
    etfTarget.sha1 = sha1Hex(etfBytes);
    etfTarget.size = etfBytes.size();
    etfTarget.source = QStringLiteral("modrinth");
    AgentHostModTarget dupTarget;
    dupTarget.projectId = QStringLiteral("1380105");
    dupTarget.versionId = QStringLiteral("ver-dup-116");
    dupTarget.versionNumber = QStringLiteral("1.1.6");
    dupTarget.modId = QStringLiteral("duplicationless");
    dupTarget.fileName = QStringLiteral("duplicationless-1.1.6.jar");
    dupTarget.sha1 = sha1Hex(dupBytes);
    dupTarget.size = dupBytes.size();
    dupTarget.source = QStringLiteral("curseforge");
    modHost.targets.insert(emfTarget.projectId, emfTarget);
    modHost.targets.insert(etfTarget.projectId, etfTarget);
    modHost.targets.insert(dupTarget.projectId, dupTarget);
    modHost.bodies.insert(emfTarget.fileName, emfBytes);
    modHost.bodies.insert(etfTarget.fileName, etfBytes);
    modHost.bodies.insert(dupTarget.fileName, dupBytes);

    AgentModToolEngine modEngine(&host, &modHost, provider, QCoreApplication::instance());
    bool modDelivered = false;
    AgentToolResult modResult;
    modEngine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &value) {
        modDelivered = true;
        modResult = value;
    });
    const auto resetCollector = [&] {
        modDelivered = false;
        modResult = {};
    };
    const auto resolveAndWait = [&](const AgentToolResult &asked) {
        if (asked.status != AgentToolResult::Status::ApprovalRequired) return;
        modEngine.resolveApproval(approvalIdOf(asked), true);
        waitFor([&] { return modDelivered; });
    };

    const AgentToolResult solveAsk = modEngine.invoke(callFor(
        QStringLiteral("mods.resolveCompatibleSet"),
        QJsonObject{
            {QStringLiteral("targets"),
             QJsonArray{
                 QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-emf")},
                             {QStringLiteral("modId"), QStringLiteral("entity_model_features")},
                             {QStringLiteral("source"), QStringLiteral("modrinth")}},
                 QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-etf")},
                             {QStringLiteral("modId"), QStringLiteral("entity_texture_features")},
                             {QStringLiteral("source"), QStringLiteral("modrinth")}},
                 QJsonObject{{QStringLiteral("projectId"), QStringLiteral("1380105")},
                             {QStringLiteral("modId"), QStringLiteral("duplicationless")},
                             {QStringLiteral("source"), QStringLiteral("curseforge")}}}}}));
    resolveAndWait(solveAsk);
    bool sawDupChange = false;
    for (const QJsonValue &value : modResult.data.value(QStringLiteral("changes")).toArray()) {
        const QJsonObject change = value.toObject();
        if (change.value(QStringLiteral("modId")).toString() ==
                QStringLiteral("duplicationless") &&
            change.value(QStringLiteral("kind")).toString() == QStringLiteral("install") &&
            change.value(QStringLiteral("source")).toString() == QStringLiteral("curseforge")) {
            sawDupChange = true;
        }
    }
    out->expect(modDelivered && modResult.status == AgentToolResult::Status::Ok &&
                    modResult.data.value(QStringLiteral("installedConstraintsChecked")).toBool() &&
                    sawDupChange,
                QStringLiteral("CASE-2：求解器报告已装 fluidium 缺失的 duplicationless"),
                modResult.summary);

    // 事务工作区：铺旧 ETF/EMF，走 CurseForge 装 duplicationless、Modrinth 装 EMF 自动带 ETF。
    AgentWorkspaceStore workspaces;
    AgentWorkspaceRecord workspace;
    workspace.id = AgentWorkspaceStore::newId();
    workspace.sourceInstanceId = instanceId;
    workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
    workspace.rootPath = workspaces.workspaceRoot(workspace.id);
    workspace.status = QStringLiteral("ready");
    const QString workspaceMods = workspace.rootPath + QStringLiteral("/versions/") +
                                  workspace.versionId + QStringLiteral("/mods");
    QDir().mkpath(workspaceMods);
    writeBytes(workspaceMods + QStringLiteral("/fluidium-1.0.jar"), fluidiumBytes);
    writeBytes(workspaceMods + QStringLiteral("/emf-3.2.1.jar"), oldEmfBytes);
    writeBytes(workspaceMods + QStringLiteral("/etf-7.1.0.jar"), oldEtfBytes);
    QString problem;
    out->expect(workspaces.create(workspace, &problem), QStringLiteral("CASE-2：建事务工作区"));
    AgentRepairTransactionStore transactions;
    AgentRepairTransactionRecord tx;
    tx.id = AgentRepairTransactionStore::newId();
    tx.instanceId = instanceId;
    tx.workspaceId = workspace.id;
    tx.state = QStringLiteral("ready");
    tx.scopes = QStringList{QStringLiteral("mods")};
    out->expect(transactions.create(tx, &problem), QStringLiteral("CASE-2：建事务记录"));

    resetCollector();
    const AgentToolResult cfAsk = modEngine.invoke(callFor(
        QStringLiteral("mods.installFix"),
        QJsonObject{{QStringLiteral("projectId"), QStringLiteral("1380105")},
                    {QStringLiteral("source"), QStringLiteral("curseforge")},
                    {QStringLiteral("workspaceId"), workspace.id}}));
    resolveAndWait(cfAsk);
    out->expect(modDelivered && modResult.status == AgentToolResult::Status::Ok &&
                    modResult.data.value(QStringLiteral("source")).toString() ==
                        QStringLiteral("curseforge") &&
                    QFileInfo::exists(workspaceMods + QStringLiteral("/duplicationless-1.1.6.jar")),
                QStringLiteral("CASE-2：mods.installFix(source=curseforge) 在工作区成功"),
                modResult.summary);

    resetCollector();
    const AgentToolResult emfAsk = modEngine.invoke(callFor(
        QStringLiteral("mods.installFix"),
        QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-emf")},
                    {QStringLiteral("source"), QStringLiteral("modrinth")},
                    {QStringLiteral("workspaceId"), workspace.id}}));
    resolveAndWait(emfAsk);
    const QStringList modsAfterEmf =
        QDir(workspaceMods).entryList(QDir::Files, QDir::Name);
    int etfJarCount = 0;
    for (const QString &name : modsAfterEmf) {
        if (name.startsWith(QStringLiteral("etf-"), Qt::CaseInsensitive)) ++etfJarCount;
    }
    out->expect(modDelivered && modResult.status == AgentToolResult::Status::Ok &&
                    QFileInfo::exists(workspaceMods + QStringLiteral("/emf-3.2.2.jar")) &&
                    QFileInfo::exists(workspaceMods + QStringLiteral("/etf-7.2.9.jar")) &&
                    !QFileInfo::exists(workspaceMods + QStringLiteral("/etf-7.1.0.jar")) &&
                    !QFileInfo::exists(workspaceMods + QStringLiteral("/emf-3.2.1.jar")) &&
                    etfJarCount == 1,
                QStringLiteral("CASE-2：EMF 自动依赖替换旧 ETF 且无重复 JAR"),
                modsAfterEmf.join(QLatin1Char(',')));

    resetCollector();
    const AgentToolResult etfAsk = modEngine.invoke(callFor(
        QStringLiteral("mods.installFix"),
        QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-etf")},
                    {QStringLiteral("source"), QStringLiteral("modrinth")},
                    {QStringLiteral("workspaceId"), workspace.id}}));
    resolveAndWait(etfAsk);
    out->expect(modDelivered && modResult.status == AgentToolResult::Status::Ok &&
                    modResult.data.value(QStringLiteral("alreadyInstalled")).toBool() &&
                    !modResult.data.value(QStringLiteral("skippedExisting")).toArray().isEmpty() &&
                    QDir(workspaceMods).entryList(QDir::Files, QDir::Name) == modsAfterEmf,
                QStringLiteral("CASE-2：重复安装 ETF 幂等且不产生新文件"),
                modResult.summary);

    // workflow.amendPlan 省略 workspaceId / transactionId 仍可执行成功。
    AgentWorkflow workflow;
    workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
    workflow.setInstanceId(instanceId);
    AgentWorkflowEngine workflowEngine(&workflow);
    const QJsonObject beginArgs{
        {QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
    QList<AgentPlanStep> initialSteps;
    AgentPlanStep beginStep;
    beginStep.tool = QStringLiteral("repair.begin");
    beginStep.arguments = beginArgs;
    beginStep.reason = QStringLiteral("开事务");
    initialSteps.append(beginStep);
    AgentPlanStep initialVerify;
    initialVerify.tool = QStringLiteral("diagnostics.startup");
    initialVerify.reason = QStringLiteral("初始验证");
    initialVerify.verify = true;
    initialSteps.append(initialVerify);
    out->expect(workflow.submitPlan(QStringLiteral("CASE-2 计划"), initialSteps, &problem),
                QStringLiteral("CASE-2：初始计划可提交"), problem);
    workflow.approvePlan(true);
    AgentToolResult beginResult;
    beginResult.status = AgentToolResult::Status::Ok;
    beginResult.summary = QStringLiteral("ok");
    beginResult.data = QJsonObject{
        {QStringLiteral("transactionId"), tx.id},
        {QStringLiteral("workspaceId"), workspace.id},
        {QStringLiteral("evidence"),
         QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("E1")},
                                {QStringLiteral("kind"), QStringLiteral("tool")}}}}};
    workflow.recordResult(callFor(QStringLiteral("repair.begin"), beginArgs), beginResult);
    out->expect(workflow.nextStepIndex() == 1,
                QStringLiteral("CASE-2：初始 repair.begin 已推进"));

    const auto stepJson = [](const QString &tool, const QJsonObject &arguments, bool verify) {
        return QJsonObject{{QStringLiteral("tool"), tool},
                           {QStringLiteral("arguments"), arguments},
                           {QStringLiteral("reason"), QStringLiteral("原因")},
                           {QStringLiteral("verify"), verify}};
    };
    const AgentToolResult amendCard = workflowEngine.invoke(callFor(
        QStringLiteral("workflow.amendPlan"),
        QJsonObject{{QStringLiteral("planSteps"),
                     QJsonArray{stepJson(QStringLiteral("fs.write"),
                                         QJsonObject{{QStringLiteral("path"),
                                                      QStringLiteral("config/a.toml")},
                                                     {QStringLiteral("content"),
                                                      QStringLiteral("body")}},
                                         false),
                                stepJson(QStringLiteral("repair.verify"),
                                         QJsonObject{{QStringLiteral("milestone"),
                                                      QStringLiteral("main_menu")}},
                                         true)}}}));
    out->expect(amendCard.status == AgentToolResult::Status::ApprovalRequired &&
                    amendCard.data.value(QStringLiteral("startIndex")).toInt() == 1,
                QStringLiteral("CASE-2：amendPlan 允许省略 workspaceId/transactionId 并返回 startIndex"),
                amendCard.summary);
    const AgentToolResult amendedApproved =
        workflowEngine.resolveApproval(approvalIdOf(amendCard), true);
    out->expect(amendedApproved.status == AgentToolResult::Status::Ok &&
                    workflow.planApproved(),
                QStringLiteral("CASE-2：amendPlan 计划卡可批准"));

    StubWriteEngine stub;
    AgentCompositeToolEngine composite;
    composite.addEngine(&stub);
    composite.setWorkflow(&workflow);
    AgentExecutionController controller;
    controller.setEngine(&composite);
    controller.setWorkflow(&workflow);
    controller.beginIncident();
    const AgentToolResult writeResult = controller.invoke(callFor(
        QStringLiteral("fs.write"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                    {QStringLiteral("content"), QStringLiteral("body")}}));
    out->expect(writeResult.status == AgentToolResult::Status::Ok &&
                    !stub.calls.isEmpty() &&
                    stub.calls.constLast().arguments.value(QStringLiteral("workspaceId"))
                            .toString() == workspace.id &&
                    workflow.nextStepIndex() == 2,
                QStringLiteral("CASE-2：amendPlan 省略 workspaceId 的执行步自动注入并成功"),
                writeResult.summary);
    const AgentToolResult verifyStepResult = controller.invoke(callFor(
        QStringLiteral("repair.verify"),
        QJsonObject{{QStringLiteral("milestone"), QStringLiteral("main_menu")}}));
    out->expect(verifyStepResult.status == AgentToolResult::Status::Ok &&
                    stub.calls.constLast().arguments.value(QStringLiteral("transactionId"))
                            .toString() == tx.id &&
                    workflow.nextStepIndex() == 3,
                QStringLiteral("CASE-2：省略 transactionId 的验证步自动注入并成功"),
                verifyStepResult.summary);

    transactions.updateState(tx.id, QStringLiteral("rolled_back"), QString(), nullptr);
    workspaces.remove(workspace.id, true, nullptr);
}

inline Result runAll() {
    Result result;
    QTemporaryDir scratch;
    if (!scratch.isValid()) {
        result.expect(false, QStringLiteral("回归夹具：临时目录可建"));
        return result;
    }
    runCase1(scratch.filePath(QStringLiteral("case1")), &result);
    runCase2(scratch.filePath(QStringLiteral("case2")), &result);
    return result;
}

}  // namespace RescueFixtures
