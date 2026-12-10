/**
 * @file AgentCrashRescueCases.cpp
 * @brief R19 崩溃急救用例库与假模型执行链回放。
 *
 * 用例数据在 `tests/meta/agent/crash_cases/`；每个文件是一份脱敏现场，包含
 * `report`（引用已有夹具）或 `log`（内嵌日志）、模组清单、实例配置和期望结果。
 * 剧本走真实工具引擎，启动器宿主将事务限制在测试目录。
 */

#include "Support.hpp"

#include "AgentLauncherTestHost.hpp"

#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentCrashSnapshot.hpp"
#include "agent/AgentExecutionController.hpp"
#include "agent/AgentKnowledgeRules.hpp"
#include "agent/AgentLauncherTools.hpp"
#include "agent/AgentLoop.hpp"
#include "agent/AgentModelClient.hpp"
#include "agent/AgentRepairToolEngine.hpp"
#include "agent/AgentTestLaunchToolEngine.hpp"
#include "agent/AgentWorkflowEngine.hpp"
#include "agent/AgentWorkspaceStore.hpp"

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <utility>

namespace {

QString caseDir() {
    return QStringLiteral(REPO_ROOT_PATH) + QStringLiteral("/tests/meta/agent/crash_cases");
}

QString readText(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(file.readAll());
}

QString readCaseLog(const QJsonObject &object) {
    const QString inlineLog = object.value(QStringLiteral("log")).toString();
    if (!inlineLog.isEmpty()) return inlineLog;
    const QString source = object.value(QStringLiteral("report")).toString();
    if (source.isEmpty()) return {};
    return readText(QStringLiteral(REPO_ROOT_PATH) + QStringLiteral("/tests/meta/agent/") + source);
}

QStringList matchedRuleIds(const QJsonObject &snapshot) {
    QStringList ids;
    for (const QJsonValue &value : snapshot.value(QStringLiteral("matchedRules")).toArray()) {
        ids.append(value.toString());
    }
    return ids;
}

QString workspaceVersionDir(const AgentWorkspaceRecord &workspace) {
    return workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId;
}

class ReplayLauncherHost final : public AgentLauncherTestHost {
public:
    explicit ReplayLauncherHost(const QString &log) {
        logPath = log;
        exitFacts.crashed = true;
    }

    bool crashReports(const QString &, QList<AgentHostCrashReport> *items, QString *) override {
        items->clear();
        return true;
    }

    bool logSources(const QString &id, QList<AgentHostLogSource> *items,
                    QString *problem) override {
        ++sourceLookups;
        return AgentLauncherTestHost::logSources(id, items, problem);
    }

    int sourceLookups = 0;
};

class ReplayRepairHost final : public QObject, public AgentRepairHost, public AgentLaunchHost {
public:
    ReplayRepairHost(QString sourceDir, QString modPath)
        : m_sourceDir(std::move(sourceDir)), m_modPath(std::move(modPath)) {}

    bool beginTransaction(const QString &instanceId, const QStringList &scopes,
                          const BeginCompletion &done, QString *problem) override {
        AgentWorkspaceRecord workspace;
        workspace.id = AgentWorkspaceStore::newId();
        workspace.sourceInstanceId = instanceId;
        workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
        workspace.rootPath = m_workspaces.workspaceRoot(workspace.id);
        workspace.status = QStringLiteral("ready");

        AgentRepairTransactionRecord transaction;
        transaction.id = AgentRepairTransactionStore::newId();
        transaction.instanceId = instanceId;
        transaction.workspaceId = workspace.id;
        transaction.state = QStringLiteral("ready");
        transaction.scopes = scopes;
        transaction.baseline = AgentRepairTransactionStore::captureBaseline(m_sourceDir, scopes,
                                                                           problem);
        const QString source = QDir(m_sourceDir).filePath(m_modPath);
        const QString copy = QDir(workspaceVersionDir(workspace)).filePath(m_modPath);
        if (!transaction.baseline.contains(m_modPath) ||
            !QDir().mkpath(QFileInfo(copy).absolutePath()) || !QFile::copy(source, copy) ||
            !m_workspaces.create(workspace, problem) ||
            !m_transactions.create(transaction, problem)) {
            return false;
        }
        const AgentRepairBeginResult result{true, transaction.id, workspace.id,
                                            QFileInfo(source).size(), {}};
        QTimer::singleShot(0, this, [done, result] { done(result); });
        return true;
    }

    bool finishTransaction(const QString &id, bool commit, const FinishCompletion &done,
                           QString *problem) override {
        // 此夹具只回滚尚未写回的事务。保留工作区供检查，与启动器常规回滚一致。
        AgentRepairTransactionRecord transaction;
        if (commit || !m_transactions.load(id, &transaction, problem) || !transaction.active() ||
            !m_workspaces.updateStatus(transaction.workspaceId, QStringLiteral("rolled_back"), problem) ||
            !m_transactions.updateState(id, QStringLiteral("rolled_back"), {}, problem)) {
            return false;
        }
        const AgentRepairFinishResult result{true, false, id, {}, {}, {}};
        QTimer::singleShot(0, this, [done, result] { done(result); });
        return true;
    }

    bool startTestLaunch(const QString &, const QString &workspaceId,
                         const AgentTestLaunchOptions &, const Completion &done,
                         QString *) override {
        launchWorkspaceId = workspaceId;
        launchCompletion = done;
        return true;
    }

    void cancelTestLaunch() override { launchCompletion = {}; }

    QString launchWorkspaceId;
    Completion launchCompletion;

private:
    QString m_sourceDir;
    QString m_modPath;
    AgentWorkspaceStore m_workspaces;
    AgentRepairTransactionStore m_transactions;
};

class ScriptedCrashModel final : public AgentModelClient {
public:
    void start(const Agent::ModelRequest &request) override {
        if (replies.isEmpty()) {
            QTimer::singleShot(0, this, [this, id = request.requestId] {
                emit failed(id, Agent::Error{Agent::ErrorKind::ToolError});
            });
            return;
        }
        Agent::ModelReply reply;
        reply.message.role = Agent::Role::Assistant;
        reply.message.status = Agent::MessageStatus::Complete;
        reply.message.toolCalls = replies.takeFirst();
        if (reply.message.toolCalls.isEmpty()) reply.message.content = QStringLiteral("Done.");
        QTimer::singleShot(0, this, [this, id = request.requestId, reply] {
            emit finished(id, reply);
        });
    }
    void cancel(const QString &) override {}
    void testConnection(const Agent::ModelRequest &) override {}

    QList<QList<Agent::ToolCall>> replies;
};

Agent::ToolCall toolCall(const QString &id, const QString &name, const QJsonObject &args = {}) {
    Agent::ToolCall call;
    call.id = id;
    call.name = AgentToolRegistry::wireName(name);
    call.arguments = args;
    return call;
}

QJsonObject planStep(const QString &tool, const QJsonObject &args, bool verify = false) {
    return QJsonObject{{QStringLiteral("tool"), tool},
                       {QStringLiteral("arguments"), args},
                       {QStringLiteral("reason"), QStringLiteral("Crash regression fixture")},
                       {QStringLiteral("verify"), verify}};
}

class CrashReplay {
public:
    CrashReplay(AgentLauncherHost *launcherHost, ReplayRepairHost *repairHost,
                const AgentToolContext &context, const QString &logPath)
        : launcher(launcherHost, [context](QString *) { return context; }),
          launch(repairHost, [context](QString *) { return context; }),
          repair(repairHost, repairHost, [context](QString *) { return context; }),
          workflowTools(&workflow), loop(&model) {
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        workflow.setInstanceId(context.instanceId);
        composite.addEngine(&launcher);
        composite.addEngine(&launch);
        composite.addEngine(&repair);
        composite.addEngine(&workflowTools);
        composite.setWorkflow(&workflow);
        execution.setEngine(&composite);
        execution.setWorkflow(&workflow);
        execution.beginIncident();
        AgentRepairState::State incident;
        incident.incidentId = QStringLiteral("incident-r19b");
        incident.instanceId = context.instanceId;
        execution.setRepairState(context.sessionId, incident, [logPath] {
            const QFileInfo log(logPath);
            if (!log.isFile()) return QString();
            return QStringLiteral("%1:%2").arg(log.size()).arg(log.lastModified().toMSecsSinceEpoch());
        });

        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("scripted-crash-replay");
        config.apiKey = QStringLiteral("test");
        config.systemPrompt = QStringLiteral("Crash rescue regression fixture.");
        loop.setConfig(config);
        loop.setToolEngine(&execution);
        QObject::connect(&loop, &AgentLoop::approvalRequested, &loop,
                         [this](const QString &, const Agent::ToolCall &call, const QJsonObject &) {
            approvals.append(call.id);
            QTimer::singleShot(0, &loop, [this, id = call.id] {
                loop.resolveApproval(allowedApprovals.contains(id));
            });
        });
    }

    bool turn(const QString &text, QList<QList<Agent::ToolCall>> replies,
              AgentLoop::State expected = AgentLoop::State::Completed) {
        model.replies = std::move(replies);
        auto history = loop.history();
        Agent::Message user;
        user.id = QStringLiteral("user-%1").arg(history.size());
        user.role = Agent::Role::User;
        user.status = Agent::MessageStatus::Complete;
        user.content = text;
        user.createdAt = QDateTime::currentDateTimeUtc();
        history.append(user);
        loop.setHistory(history);
        execution.ensureIncident();

        QEventLoop wait;
        QTimer deadline;
        deadline.setSingleShot(true);
        QObject::connect(&deadline, &QTimer::timeout, &wait, &QEventLoop::quit);
        QObject::connect(&loop, &AgentLoop::stateChanged, &wait, [&](AgentLoop::State state) {
            if (state == expected || state == AgentLoop::State::Failed ||
                state == AgentLoop::State::Cancelled || state == AgentLoop::State::Completed) {
                wait.quit();
            }
        });
        loop.start();
        if (loop.busy() && loop.state() != expected) {
            deadline.start(5000);
            wait.exec();
        }
        // ExecutingTool 先于真正的引擎派发；退出事件循环后宿主已收到调用。
        const bool ok = loop.state() == expected && model.replies.isEmpty();
        check(ok, QStringLiteral("崩溃剧本：回合达到预期状态"),
              AgentLoop::stateName(loop.state()));
        return ok;
    }

    Agent::Message toolMessage(const QString &id) const {
        for (const auto &message : loop.history()) {
            if (message.role == Agent::Role::Tool && message.toolCallId == id) return message;
        }
        return {};
    }

    QJsonObject result(const QString &id) const {
        return QJsonDocument::fromJson(toolMessage(id).content.toUtf8()).object();
    }

    QJsonObject data(const QString &id) const {
        return result(id).value(QStringLiteral("data")).toObject();
    }

    bool pairedCalls(const QStringList &expectedIds) const {
        QHash<QString, QString> pendingCalls;
        QSet<QString> completedIds;
        for (const auto &message : loop.history()) {
            if (message.role == Agent::Role::Assistant) {
                for (const auto &call : message.toolCalls) {
                    if (call.id.isEmpty() || pendingCalls.contains(call.id) ||
                        completedIds.contains(call.id)) return false;
                    pendingCalls.insert(call.id, call.name);
                }
            } else if (message.role == Agent::Role::Tool) {
                const QString name = pendingCalls.take(message.toolCallId);
                if (name.isEmpty() || name != message.toolName) return false;
                completedIds.insert(message.toolCallId);
            }
        }
        return pendingCalls.isEmpty() &&
               completedIds == QSet<QString>(expectedIds.cbegin(), expectedIds.cend());
    }

    AgentWorkflow workflow;
    AgentExecutionController execution;
    AgentLauncherTools launcher;
    AgentTestLaunchToolEngine launch;
    AgentRepairToolEngine repair;
    AgentWorkflowEngine workflowTools;
    AgentCompositeToolEngine composite;
    ScriptedCrashModel model;
    AgentLoop loop;
    QSet<QString> allowedApprovals;
    QStringList approvals;
};

void replayCrashRepair(const QJsonObject &fixture) {
    const QString instanceId = QStringLiteral("r19b-") + fixture.value(QStringLiteral("id")).toString();
    const QString instanceDir = AppPaths::versionDir(instanceId);
    const QString logPath = QDir(instanceDir).filePath(QStringLiteral("logs/latest.log"));
    const QString log = readCaseLog(fixture);
    const QString mod = fixture.value(QStringLiteral("mods")).toArray().at(0).toString();
    const QString fileName = mod.section(QLatin1Char('@'), 0, 0) + QStringLiteral(".jar");
    const QString modPath = QStringLiteral("mods/") + fileName;
    const QString sourceMod = QDir(instanceDir).filePath(modPath);
    const QByteArray modBytes = mod.toUtf8();
    const QString disabledSuffix = QStringLiteral(".disabled");
    check(!log.isEmpty() && !mod.isEmpty(), "崩溃剧本：现场含日志和模组清单");
    if (log.isEmpty() || mod.isEmpty()) return;
    writeFileAt(logPath, log.toUtf8());
    writeFileAt(sourceMod, modBytes);

    AgentToolContext context;
    context.sessionId = QStringLiteral("session-r19b");
    context.instanceId = instanceId;
    context.instanceName = fixture.value(QStringLiteral("title")).toString();
    context.rootPath = instanceDir;
    ReplayLauncherHost launcherHost(logPath);
    auto &facts = launcherHost.instances.emplaceBack();
    const QJsonObject instance = fixture.value(QStringLiteral("instance")).toObject();
    facts.instanceId = instanceId;
    facts.instanceName = context.instanceName;
    facts.minecraftVersion = instance.value(QStringLiteral("minecraft")).toString();
    facts.loaderName = instance.value(QStringLiteral("loader")).toString();
    facts.loaderVersion = instance.value(QStringLiteral("loaderVersion")).toString();
    facts.usedJavaMajor = instance.value(QStringLiteral("java")).toInt();
    ReplayRepairHost repairHost(instanceDir, modPath);
    CrashReplay replay(&launcherHost, &repairHost, context, logPath);

    const QString snapshot = QStringLiteral("diagnostics.crashSnapshot");
    const QString invalidId = QStringLiteral("bad-schema");
    const QString snapshotId = QStringLiteral("snapshot");
    if (!replay.turn(QStringLiteral("诊断实例崩溃"),
                     {{toolCall(invalidId, snapshot, {{QStringLiteral("reportId"), 42}})},
                      {toolCall(snapshotId, snapshot)}, {}})) return;
    const QJsonObject invalid = replay.result(invalidId);
    check(invalid.value(QStringLiteral("ok")) == QJsonValue(false) &&
              invalid.value(QStringLiteral("data")).toObject().value(QStringLiteral("rejectedBy")) ==
                  QJsonValue(QStringLiteral("executionController")) &&
              replay.toolMessage(invalidId).errorKind == Agent::ErrorKind::ToolError &&
              launcherHost.sourceLookups == 1,
          "崩溃剧本：schema 错误被拦截，纠正后读取一次日志");
    const QJsonObject diagnosis = replay.data(snapshotId);
    check(replay.result(snapshotId).value(QStringLiteral("ok")).toBool() &&
              matchedRuleIds(diagnosis).contains(fixture.value(QStringLiteral("rootCause")).toString()) &&
              diagnosis.value(QStringLiteral("suggestedAction")) == fixture.value(QStringLiteral("expectedAction")),
          "崩溃剧本：真实快照匹配现场根因与建议动作");

    const QString incidentId = replay.execution.repairState().incidentId;
    const QStringList repeatIds{QStringLiteral("repeat-1"), QStringLiteral("repeat-2")};
    for (const QString &id : repeatIds) {
        if (!replay.turn(QStringLiteral("继续"), {{toolCall(id, snapshot)}, {}})) return;
        const QJsonObject reused = replay.data(id);
        check(replay.result(id).value(QStringLiteral("ok")).toBool() &&
                  reused.value(QStringLiteral("reusedEvidence")).toBool() &&
                  !reused.value(QStringLiteral("evidenceIds")).toArray().isEmpty() &&
                  launcherHost.sourceLookups == 1 && !incidentId.isEmpty() &&
                  replay.execution.repairState().incidentId == incidentId,
              "崩溃剧本：继续同一事件并复用证据，诊断源没有重读",
              QString::fromUtf8(QJsonDocument(replay.result(id)).toJson(QJsonDocument::Compact)));
    }

    const QString planId = QStringLiteral("plan");
    const QString beginId = QStringLiteral("begin");
    const QString toggleId = QStringLiteral("toggle");
    const QString verifyId = QStringLiteral("verify");
    const QString rollbackId = QStringLiteral("rollback");
    const QString statusId = QStringLiteral("status");
    const QJsonObject scopes{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
    const QJsonObject toggle{{QStringLiteral("fileName"), fileName},
                             {QStringLiteral("enabled"), false}};
    QJsonObject plannedToggle = toggle;
    plannedToggle.insert(QStringLiteral("workspaceId"),
                         QJsonObject{{QStringLiteral("$from"),
                                      QStringLiteral("step:0.result.data.workspaceId")}});
    const QJsonArray steps{
        planStep(QStringLiteral("repair.begin"), scopes),
        planStep(QStringLiteral("mods.setEnabled"), plannedToggle),
        planStep(QStringLiteral("repair.verify"),
                 {{QStringLiteral("transactionId"),
                   QJsonObject{{QStringLiteral("$from"),
                                QStringLiteral("step:0.result.data.transactionId")}}}}, true),
    };
    // 决定 2 之后计划批准一次覆盖计划内的步骤：`repair.begin` 与 `mods.setEnabled`（`$from`
    // 解析后参数一致）都不再单独弹卡，只剩计划本身那张卡。
    replay.allowedApprovals = {planId};
    if (!replay.turn(QStringLiteral("继续"),
                     {{toolCall(planId, QStringLiteral("workflow.submitPlan"),
                                {{QStringLiteral("goal"), QStringLiteral("Test isolated repair")},
                                 {QStringLiteral("steps"), steps}})},
                      {toolCall(beginId, QStringLiteral("repair.begin"), scopes)},
                      {toolCall(toggleId, QStringLiteral("mods.setEnabled"), toggle)}, {}})) return;
    check(replay.approvals == QStringList{planId} &&
              replay.workflow.planApproved() && replay.workflow.nextStepIndex() == 2,
          "崩溃剧本：批准计划后按顺序完成前两步、不再逐次弹卡",
          replay.approvals.join(QLatin1Char(',')));
    const QJsonObject begun = replay.data(beginId);
    const QString transactionId = begun.value(QStringLiteral("transactionId")).toString();
    const QString workspaceId = begun.value(QStringLiteral("workspaceId")).toString();
    AgentWorkspaceStore workspaces;
    AgentWorkspaceRecord workspace;
    const bool workspaceFound = workspaces.load(workspaceId, &workspace);
    const AgentRepairState::State begunState = replay.execution.repairState();
    check(workspaceFound && !transactionId.isEmpty() &&
              begunState.transactionId == transactionId &&
              AgentRepairState::transactionWorkspace(begunState, AgentRepairTransactionStore(),
                                                     begunState.instanceId) == workspaceId,
          "崩溃剧本：事务返回真实工作区并绑定处置状态");
    if (!workspaceFound || transactionId.isEmpty()) return;
    const QString workspaceMod = QDir(workspaceVersionDir(workspace)).filePath(modPath);
    check(replay.result(toggleId).value(QStringLiteral("ok")).toBool() &&
              replay.data(toggleId).value(QStringLiteral("fileName")) ==
                  QJsonValue(fileName + disabledSuffix) &&
              !QFileInfo::exists(workspaceMod) &&
              readText(workspaceMod + disabledSuffix).toUtf8() == modBytes &&
              readText(sourceMod).toUtf8() == modBytes &&
              !QFileInfo::exists(sourceMod + disabledSuffix) && !launcherHost.renamed,
          "崩溃剧本：工作区引用取自上一步，只停用工作区里的模组",
          QString::fromUtf8(QJsonDocument(replay.result(toggleId)).toJson(QJsonDocument::Compact)));

    const QJsonObject tx{{QStringLiteral("transactionId"), transactionId}};
    if (!replay.turn(QStringLiteral("继续"),
                     {{toolCall(verifyId, QStringLiteral("repair.verify"), tx)}},
                     AgentLoop::State::ExecutingTool)) return;
    check(repairHost.launchWorkspaceId == workspaceId && bool(repairHost.launchCompletion),
          "崩溃剧本：验证在同一工作区启动并等待异步结果");
    const auto lateCompletion = repairHost.launchCompletion;
    replay.loop.cancel();
    AgentRepairTransactionRecord record;
    AgentRepairTransactionStore transactions;
    check(replay.loop.state() == AgentLoop::State::Cancelled &&
              replay.toolMessage(verifyId).errorKind == Agent::ErrorKind::Cancelled &&
              replay.data(verifyId).value(QStringLiteral("interrupted")).toBool() &&
              !repairHost.launchCompletion &&
              transactions.load(transactionId, &record) && record.active() &&
              record.state == QStringLiteral("verifying") && record.verification.isEmpty(),
          "崩溃剧本：验证中断后保留待回滚事务");
    if (lateCompletion) {
        AgentTestLaunchSummary late;
        late.ok = true;
        lateCompletion(late);
    }

    QJsonObject rollback = tx;
    rollback.insert(QStringLiteral("action"), QStringLiteral("rollback"));
    if (!replay.turn(QStringLiteral("继续"),
                     {{toolCall(rollbackId, QStringLiteral("repair.finish"), rollback)},
                      {toolCall(statusId, QStringLiteral("repair.status"))}, {}})) return;
    const auto reported = replay.data(statusId).value(QStringLiteral("transactions")).toArray();
    bool reportedRollback = false;
    for (const auto &item : reported) {
        const auto entry = item.toObject();
        if (entry.value(QStringLiteral("transactionId")).toString() == transactionId) {
            reportedRollback = entry.value(QStringLiteral("state")).toString() ==
                               QStringLiteral("rolled_back");
            break;
        }
    }
    check(replay.result(rollbackId).value(QStringLiteral("ok")).toBool() &&
              replay.data(rollbackId).value(QStringLiteral("committed")) == QJsonValue(false) &&
              reportedRollback && transactions.load(transactionId, &record) &&
              !record.active() && record.verification.isEmpty() &&
              workspaces.load(workspaceId, &workspace) && workspace.status == QStringLiteral("rolled_back") &&
              readText(sourceMod).toUtf8() == modBytes &&
              !QFileInfo::exists(sourceMod + disabledSuffix) &&
              replay.execution.repairState().transactionId.isEmpty(),
          "崩溃剧本：回滚后原实例未改，事务与工作区记录关闭");
    check(replay.pairedCalls(QStringList{invalidId, snapshotId} + repeatIds +
                            QStringList{planId, beginId, toggleId, verifyId, rollbackId, statusId}),
          "崩溃剧本：每个工具调用在历史中恰好配对一条结果");
}

/// R19b（#280 C1-3）：general 会话里对话中发现崩溃 → 自动并入急救 → 走完诊断与收尾。
void replayGeneralDiscoverCrash(const QJsonObject &fixture) {
    const QString instanceId = QStringLiteral("r19b-general-crash");
    const QString instanceDir = AppPaths::versionDir(instanceId);
    const QString logPath = QDir(instanceDir).filePath(QStringLiteral("logs/latest.log"));
    const QString log = readCaseLog(fixture);
    check(!log.isEmpty(), "R19b general→急救：现场含脱敏日志");
    if (log.isEmpty()) return;
    writeFileAt(logPath, log.toUtf8());

    AgentToolContext context;
    context.sessionId = QStringLiteral("session-r19b-general");
    context.instanceId = instanceId;
    context.instanceName = fixture.value(QStringLiteral("title")).toString();
    context.rootPath = instanceDir;
    ReplayLauncherHost launcherHost(logPath);
    auto &facts = launcherHost.instances.emplaceBack();
    const QJsonObject instance = fixture.value(QStringLiteral("instance")).toObject();
    facts.instanceId = instanceId;
    facts.instanceName = context.instanceName;
    facts.minecraftVersion = instance.value(QStringLiteral("minecraft")).toString();
    facts.loaderName = instance.value(QStringLiteral("loader")).toString();
    facts.loaderVersion = instance.value(QStringLiteral("loaderVersion")).toString();
    facts.usedJavaMajor = instance.value(QStringLiteral("java")).toInt();
    ReplayRepairHost repairHost(instanceDir, QStringLiteral("mods/dummy.jar"));
    CrashReplay replay(&launcherHost, &repairHost, context, logPath);

    // 只有一种会话：发现崩溃不改系统提示，crash-rescue / repair-plan 附在工具结果上（#317 E3）。
    replay.workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
    AgentRepairState::State initial = AgentRepairState::fresh(
        context.sessionId, instanceId, QStringLiteral("general"),
        QString::fromLatin1(AgentRepairState::Reason::kNewSession));
    replay.execution.setRepairState(context.sessionId, initial, [logPath] {
        const QFileInfo f(logPath);
        return f.isFile() ? QStringLiteral("%1:%2").arg(f.size()).arg(f.lastModified().toMSecsSinceEpoch())
                          : QString();
    });
    const QString incidentBefore = replay.execution.repairState().incidentId;
    const QString promptBefore = replay.workflow.skill().systemPrompt;
    QStringList notices;
    replay.execution.onCrashDetected = [&](const QString &, bool isNew) {
        if (!isNew) notices.append(AgentExecutionController::crashNoticeText(false));
    };

    // 先在 general 里采一条只读证据并批准一份计划，再由 crashSnapshot 发现真实崩溃。
    const QString ctxId = QStringLiteral("g-ctx");
    const QString planId = QStringLiteral("g-plan");
    const QString snapId = QStringLiteral("g-snap");
    const QString blockedId = QStringLiteral("g-blocked");
    const QString finishId = QStringLiteral("g-finish");
    const QJsonArray steps{
        planStep(QStringLiteral("repair.begin"),
                 {{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}}),
        planStep(QStringLiteral("diagnostics.crashSnapshot"), {}, true),
    };
    replay.allowedApprovals = {planId};
    if (!replay.turn(QStringLiteral("游戏好像起不来，帮我查一下"),
                     {{toolCall(ctxId, QStringLiteral("instance.context"))},
                      {toolCall(planId, QStringLiteral("workflow.submitPlan"),
                                {{QStringLiteral("goal"), QStringLiteral("检查实例并定位问题")},
                                 {QStringLiteral("steps"), steps}})},
                      {toolCall(snapId, QStringLiteral("diagnostics.crashSnapshot"))}, {}})) {
        return;
    }

    const AgentRepairState::State mid = replay.execution.repairState();
    check(!mid.crashKey.isEmpty() && mid.crashKey.startsWith(instanceId + QLatin1Char('|')),
          "R19b general→急救：crashKey 已写入", mid.crashKey);
    check(mid.incidentId == incidentBefore,
          "R19b general→急救：并入急救不换 incidentId", mid.incidentId);
    check(mid.skill == QStringLiteral("general") &&
              replay.workflow.skill().id == QStringLiteral("general") &&
              replay.workflow.skill().systemPrompt == promptBefore,
          "R19b 发现崩溃：系统提示与技能定义不变", mid.skill);
    check(replay.result(snapId).value(QStringLiteral("attachedSkills")).toString().contains(
              QStringLiteral("Attached skill: crash-rescue")) &&
              replay.result(snapId).value(QStringLiteral("attachedSkills")).toString().contains(
                  QStringLiteral("Attached skill: repair-plan")),
          "R19b 发现崩溃：那条工具结果带上 crash-rescue + repair-plan",
          replay.result(snapId).value(QStringLiteral("attachedSkills")).toString().left(80));
    check(replay.workflow.planApproved() && replay.workflow.planSteps().size() == 2 &&
              mid.evidence.size() >= 2 && !replay.execution.evidenceIds().isEmpty(),
          "R19b general→急救：原有计划与证据保留",
          QStringLiteral("steps=%1 evidence=%2")
              .arg(replay.workflow.planSteps().size())
              .arg(mid.evidence.size()));
    check(notices == QStringList{QStringLiteral("已按崩溃急救流程处理。")},
          "R19b 发现崩溃：发出「已按崩溃急救流程处理。」通知",
          notices.join(QStringLiteral("; ")));

    // 并入急救后走完受阻上报与 workflow.finish 收尾。
    if (!replay.turn(
            QStringLiteral("继续收尾"),
            {{toolCall(blockedId, QStringLiteral("workflow.reportBlocked"),
                       {{QStringLiteral("task"), QStringLiteral("补装缺失依赖")},
                        {QStringLiteral("reason"), QStringLiteral("missing_capability")},
                        {QStringLiteral("detail"), QStringLiteral("当前夹具未接入平台下载")},
                        {QStringLiteral("rootCause"),
                         fixture.value(QStringLiteral("rootCause")).toString()},
                        {QStringLiteral("status"), QStringLiteral("needs_user")}})},
             {toolCall(finishId, QStringLiteral("workflow.finish"),
                       {{QStringLiteral("report"),
                         QStringLiteral("已确认 Fabric 模组依赖冲突，未改动文件，无需回退。")},
                        {QStringLiteral("unresolved"),
                         QStringLiteral("需补装缺失依赖模组")},
                        {QStringLiteral("rootCause"),
                         fixture.value(QStringLiteral("rootCause")).toString()},
                        {QStringLiteral("status"), QStringLiteral("needs_user")}})},
             {}})) {
        return;
    }

    check(replay.result(finishId).value(QStringLiteral("ok")).toBool(),
          "R19b general→急救：走完诊断与 workflow.finish 收尾",
          QString::fromUtf8(QJsonDocument(replay.result(finishId)).toJson(QJsonDocument::Compact)));
    check(replay.pairedCalls({ctxId, planId, snapId, blockedId, finishId}),
          "R19b general→急救：每个工具调用均配对结果");
}

}  // namespace

void runAgentCrashRescueCasesTests() {
    const QDir dir(caseDir());
    const QStringList files = dir.entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name);
    check(files.size() >= 30, "崩溃用例库：至少 30 个脱敏现场", QString::number(files.size()));

    const AgentKnowledge::CrashRuleSet rules = AgentKnowledge::loadCrashRules();
    check(rules.ok() && !rules.rules.isEmpty(), "崩溃用例库：规则集可加载", rules.resourceProblem);

    int checked = 0;
    QStringList primaryRules;
    for (const QString &fileName : files) {
        const QJsonObject object =
            QJsonDocument::fromJson(readText(dir.filePath(fileName)).toUtf8()).object();
        const QString id = object.value(QStringLiteral("id")).toString();
        check(!id.isEmpty(), QStringLiteral("崩溃用例 %1：有 id").arg(fileName));
        if (id.isEmpty()) continue;

        const QString log = readCaseLog(object);
        check(!log.isEmpty(), QStringLiteral("崩溃用例 %1：有脱敏日志").arg(id));
        if (log.isEmpty()) continue;

        AgentCrashSnapshot::SnapshotInput input;
        input.parsed = AgentCrashSnapshot::parse(log);
        input.rules = rules;
        input.sourceKind = input.parsed.kind;
        input.sourceLabel = QStringLiteral("tests/meta/agent/crash_cases/") + fileName;
        // `mods` 是 JSON Array（形如 `"examplelib@1.2.0"`），不是对象：按 `@` 拆出 id 与版本。
        for (const QJsonValue &value : object.value(QStringLiteral("mods")).toArray()) {
            const QString entry = value.toString().trimmed();
            if (entry.isEmpty()) continue;
            const QString id = entry.section(QLatin1Char('@'), 0, 0).trimmed();
            const QString version = entry.section(QLatin1Char('@'), 1, 1).trimmed();
            if (!id.isEmpty()) input.modVersions.insert(id.toLower(), version);
        }
        const AgentCrashSnapshot::Snapshot snapshot = AgentCrashSnapshot::build(input);
        const QString expectedRule = object.value(QStringLiteral("rootCause")).toString();
        check(matchedRuleIds(snapshot.json).contains(expectedRule),
              QStringLiteral("崩溃用例 %1：命中根因 %2").arg(id, expectedRule),
              matchedRuleIds(snapshot.json).join(QStringLiteral(",")));
        // 主命中＝优先级最高那条；每条规则至少要有 1 份用例主命中，否则规则永远测不到。
        const QStringList hits = matchedRuleIds(snapshot.json);
        if (!hits.isEmpty()) primaryRules.append(hits.constFirst());

        const QJsonObject crash = snapshot.json.value(QStringLiteral("crash")).toObject();
        check(crash.value(QStringLiteral("phase")).toString() ==
                  object.value(QStringLiteral("phase")).toString(),
              QStringLiteral("崩溃用例 %1：阶段一致").arg(id),
              crash.value(QStringLiteral("phase")).toString());
        check(snapshot.json.value(QStringLiteral("suggestedAction")).toString() ==
                  object.value(QStringLiteral("expectedAction")).toString(),
              QStringLiteral("崩溃用例 %1：建议动作一致").arg(id),
              snapshot.json.value(QStringLiteral("suggestedAction")).toString());
        ++checked;
    }
    check(checked >= 30, "崩溃用例库：全部现场完成回放", QString::number(checked));

    QStringList uncovered;
    for (const AgentKnowledge::CrashRule &rule : rules.rules) {
        if (!primaryRules.contains(rule.id)) uncovered.append(rule.id);
    }
    check(uncovered.isEmpty(), "崩溃用例库：每条规则至少有一份用例主命中",
          uncovered.join(QStringLiteral(",")));

    const QString replayFixture = dir.filePath(QStringLiteral("fabric-dependency-conflict.json"));
    const QJsonObject fixtureObject =
        QJsonDocument::fromJson(readText(replayFixture).toUtf8()).object();
    replayCrashRepair(fixtureObject);
    replayGeneralDiscoverCrash(fixtureObject);
}

