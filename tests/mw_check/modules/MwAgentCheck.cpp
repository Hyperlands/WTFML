/**
 * @file MwAgentChecks.cpp
 * @brief 真 MainWindow + 假模型客户端：智能体页存在、发消息→流式→完成→落盘、停止、无明文 key。
 */

#include "Support.hpp"
#include "SignalWiring.hpp"

#include "ActivityPopover.hpp"
#include "AgentApprovalCard.hpp"
#include "AgentComposer.hpp"
#include "AgentMcpPage.hpp"
#include "AgentMessageView.hpp"
#include "AgentPage.hpp"
#include "AgentToolCard.hpp"
#include "AgentSettingsPage.hpp"
#include "AgentWebSearchPage.hpp"
#include "HudWindow.hpp"
#include <QRegularExpression>
#include "OverlayHost.hpp"
#include "agent/AgentCrashSnapshot.hpp"
#include "agent/GameBridge.hpp"
#include "agent/AgentLoaderTransaction.hpp"
#include "agent/AgentPaths.hpp"
#include "agent/AgentProviderAdapters.hpp"
#include "agent/AgentRepairState.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentWorkspaceStore.hpp"
#include "util/AppPaths.hpp"
#include "agent/AgentSessionStore.hpp"
#include "agent/AgentSessionLog.hpp"
#include "agent/AgentSecretStore.hpp"
#include "agent/AgentSettings.hpp"
#include "agent/AgentWebTools.hpp"
#include "ToggleSwitch.hpp"
#include "controllers/AgentController.hpp"
#include "controllers/AgentHandoffPicker.hpp"
#include "controllers/AgentWebCard.hpp"
#include "controllers/BackupController.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/TaskDetailController.hpp"
#include "tasks/TaskManager.hpp"
#include "auth/AccountStore.hpp"
#include "controllers/AgentLauncherHostImpl.hpp"
#include "controllers/AgentPlayHostImpl.hpp"
#include "controllers/AgentRepairRunner.hpp"
#include "controllers/AgentTestLaunchRunner.hpp"
#include "controllers/CrashReportController.hpp"
#include "support/RegionScope.hpp"
#include "agent/AgentLauncherTools.hpp"
#include "controllers/TaskDetailController.hpp"
#include "agent/AgentBackupIndex.hpp"
#include "agent/AgentModelClient.hpp"
#include "agent/OpenAiCompatibleClient.hpp"
#include "manage/BackupFiles.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QDialog>
#include <QComboBox>
#include <QHostAddress>
#include <QImage>
#include <QKeyEvent>
#include <QTcpSocket>
#include <QTcpServer>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTabWidget>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QUuid>

#include <algorithm>

namespace {

class FakeAgentModelClient : public AgentModelClient {
public:
    explicit FakeAgentModelClient(QObject *parent = nullptr) : AgentModelClient(parent) {}

    void start(const Agent::ModelRequest &request) override {
        starts += 1;
        lastRequest = request;
        const bool hold = holdNext;
        holdNext = false;
        if (request.purpose == QStringLiteral("compaction")) {
            QTimer::singleShot(0, this, [this, request] {
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.content = QStringLiteral("MW HAND-OFF SUMMARY");
                reply.message.status = Agent::MessageStatus::Complete;
                reply.usage = Agent::Usage{10, 4, false, 0, 10};
                Agent::RequestUsage usage;
                usage.requestId = request.requestId;
                usage.model = request.model;
                usage.purpose = request.purpose;
                usage.usage = reply.usage;
                emit requestUsageRecorded(request.sessionId, usage);
                emit finished(request.requestId, reply);
            });
            return;
        }
        if (!nextChatErrors.isEmpty()) {
            const Agent::Error err = nextChatErrors.takeFirst();
            QTimer::singleShot(0, this, [this, request, err] {
                emit failed(request.requestId, err);
            });
            return;
        }
        if (toolCallNext && toolRounds == 0) {
            ++toolRounds;
            QTimer::singleShot(0, this, [this, request] {
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.status = Agent::MessageStatus::Complete;
                Agent::ToolCall call;
                call.id = QStringLiteral("mw-call-1");
                call.name = QStringLiteral("fs.read");
                call.arguments = QJsonObject{{QStringLiteral("path"),
                                              QStringLiteral("config/a.toml")}};
                reply.message.toolCalls.append(call);
                emit finished(request.requestId, reply);
            });
            return;
        }
        // 按剧本发工具调用（#209 B2-4）：每一轮取一条，发完就回到普通回复。
        if (!script.isEmpty()) {
            const Agent::ToolCall call = script.takeFirst();
            QTimer::singleShot(0, this, [this, request, call] {
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.status = Agent::MessageStatus::Complete;
                reply.message.toolCalls.append(call);
                emit finished(request.requestId, reply);
            });
            return;
        }
        // 一次吐出很多小增量：控制器应当把它们攒成一两次重排（#240）。
        if (!deltasNext.isEmpty()) {
            const QStringList deltas = deltasNext.takeFirst();
            QTimer::singleShot(0, this, [this, request, deltas] {
                QString all;
                for (const QString &piece : deltas) {
                    all += piece;
                    emit textDelta(request.requestId, piece);
                }
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.content = all;
                reply.message.status = Agent::MessageStatus::Complete;
                reply.usage = Agent::Usage{12, 5, false, 3, 9};
                Agent::RequestUsage usage;
                usage.requestId = request.requestId;
                usage.model = request.model;
                usage.usage = reply.usage;
                emit requestUsageRecorded(request.sessionId, usage);
                emit finished(request.requestId, reply);
            });
            return;
        }
        QTimer::singleShot(0, this, [this, request, hold] {
            emit textDelta(request.requestId, QStringLiteral("收到："));
            emit textDelta(request.requestId, QStringLiteral("启动日志结论"));
            if (hold) return;
            Agent::ModelReply reply;
            reply.message.role = Agent::Role::Assistant;
            reply.message.content = QStringLiteral("收到：启动日志结论");
            reply.message.status = Agent::MessageStatus::Complete;
            reply.usage = Agent::Usage{12, 5, false, 3, 9};
            Agent::RequestUsage usage;
            usage.requestId = request.requestId;
            usage.model = request.model;
            usage.usage = reply.usage;
            emit requestUsageRecorded(request.sessionId, usage);
            emit finished(request.requestId, reply);
        });
    }
    /// 按当前请求吐一串增量、**不结束这一轮**：用来观察控制器的合并窗口（#240）。
    void pushDeltas(const QStringList &pieces) {
        for (const QString &piece : pieces) emit textDelta(lastRequest.requestId, piece);
    }
    /// 让在飞的那一轮当场失败（`turnFailed`）：用来测收尾路径上攒着的正文去哪了。
    void failCurrent(const QString &message) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::Network;
        error.message = message;
        emit failed(lastRequest.requestId, error);
    }
    void cancel(const QString &requestId) override {
        cancelled.append(requestId);
        Agent::RequestUsage usage;
        usage.requestId = requestId;
        usage.model = lastRequest.model;
        emit requestUsageRecorded(lastRequest.sessionId, usage);
        Agent::Error error;
        error.kind = Agent::ErrorKind::Cancelled;
        emit failed(requestId, error);
    }
    void testConnection(const Agent::ModelRequest &request) override {
        connectionRequests.append(request);
        emit connectionTested(request.requestId, true, 200, QStringLiteral("连接成功（假）。"));
    }
    // 列模型只记下请求，回包由用例手动发（好测「只认最新一次请求」）。
    void listModels(const Agent::ModelRequest &request) override { listRequests.append(request); }
    // 图片输入实测同理：只记请求，回包由用例手动发（好测「实测回来才决定发不发」）。
    void probeImageSupport(const Agent::ModelRequest &request) override {
        probeRequests.append(request);
    }

    QList<Agent::ModelRequest> connectionRequests;
    int starts = 0;
    int toolRounds = 0;
    bool holdNext = false;
    bool toolCallNext = false;
    /// 按剧本逐轮发出的工具调用（`toolCallNext` 那一格只管 `fs.read`）。
    QList<Agent::ToolCall> script;
    /// 下一次回复要吐的增量；取走一份就按它吐完并收尾（每个元素是一片正文）。
    QList<QStringList> deltasNext;
    QList<Agent::Error> nextChatErrors;
    QStringList cancelled;
    Agent::ModelRequest lastRequest;
    QList<Agent::ModelRequest> listRequests;
    QList<Agent::ModelRequest> probeRequests;
};

bool waitFor(const std::function<bool()> &predicate, int timeoutMs = 3000) {
    QElapsedTimer clock;
    clock.start();
    while (!predicate() && clock.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
    return predicate();
}

QStringList filesUnder(const QString &root) {
    QStringList files;
    QDirIterator it(root, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) files.append(it.next());
    return files;
}

}  // namespace

int MwAgentChecks(QApplication &app) {
    app.setProperty("wtfml.testAgentDisableCredentialManager", true);
    AgentProviderProfile startupProfile;
    startupProfile.id = QStringLiteral("startup-limits");
    startupProfile.baseUrl = QStringLiteral("https://api.deepseek.com");
    startupProfile.model = QStringLiteral("deepseek-flash");
    startupProfile.contextWindow = 65536;
    startupProfile.maxOutput = 4098;
    startupProfile.endpointBoundSecret = false;
    const QString legacyKey = QStringLiteral("startup-test-secret");
    check(AgentSecretStore::write(startupProfile.id, legacyKey), "模型密钥：隔离档案保存旧凭据");
    check(AgentSettings::saveProfile(startupProfile), "模型上限：旧配置写入测试目录");
    AgentSettings::setActiveProfileId(startupProfile.id);
    // MainWindow 构造时会获取游戏版本清单。给测试窗口接上本机接口，关闭每日一言。
    FakeNetwork startupNetwork;
    if (!startupNetwork.start()) return 2;
    installFakeNetworkSettings(startupNetwork);
    QSettings().setValue(QStringLiteral("Launcher/DailyQuote"), false);
    MainWindow window;
    const auto migrated = AgentSettings::profile(startupProfile.id);
    const QString startupSlot = AgentProviderAdapters::modelSecretId(migrated);
    check(migrated.endpointBoundSecret && AgentSecretStore::read(startupSlot).secret == legacyKey &&
              !AgentSecretStore::hasSecret(startupProfile.id),
          "模型密钥：只向已保存的服务迁移，并清理旧凭据");
    AgentSecretStore::clear(startupSlot);
    check(migrated.contextWindow == 1048576 && migrated.maxOutput == 384000,
          "模型上限：主窗口初始化时自动更新现有配置");
    AgentSettings::removeProfile(startupProfile.id);
    AgentSettings::setActiveProfileId(QString());
    window.show();
    QCoreApplication::processEvents();

    QTabWidget *tabs = window.findChild<QTabWidget *>(MainWindowUI::tabWidgetName());
    check(tabs != nullptr && tabs->count() == 7, "真窗口：七个选项卡（含工具箱）");
    AgentPage *page = window.findChild<AgentPage *>(QStringLiteral("agentPage"));
    check(page != nullptr && window.ui()->getAgentPage() == page,
          "真窗口：智能体页由 MainWindowUI 持有");
    AgentController *controller = window.agentController();
    check(controller != nullptr, "真窗口：AgentController 已接线");

    // 接线检查：界面按钮发了信号却没人接（#206 那类）。四处页面各自的信号都得有接收方。
    {
        const QStringList loose = page == nullptr ? QStringList{QStringLiteral("<智能体页没找到>")}
                                                  : unconnectedSignalsUnder(page);
        check(loose.isEmpty(), "接线：智能体页每个信号都有接收方", loose.join(QStringLiteral(", ")));
    }
    {
        HudWindow *hud = window.hudWindow();
        const QStringList loose =
            hud == nullptr ? QStringList{QStringLiteral("<HUD 没建>")} : unconnectedSignalsUnder(hud);
        check(loose.isEmpty(), "接线：HUD 每个信号都有接收方", loose.join(QStringLiteral(", ")));
    }

    FakeAgentModelClient fake;
    controller->setModelClientForTest(&fake);
    AgentProviderProfile profile;
    profile.id = QStringLiteral("mw-test");
    profile.name = QStringLiteral("假服务");
    profile.baseUrl = QStringLiteral("https://api.example.com/v1");
    profile.model = QStringLiteral("fake-model");
    const QString secret = QStringLiteral("sk-mw-secret-1234567890");
    controller->applyProfileForTest(profile, secret);

    check(page != nullptr && page->composer() != nullptr, "真窗口：输入框在");
    controller->sendForTest(QStringLiteral("启动就崩溃，帮我看看"));
    {
        AgentSession immediate;
        QString immediateProblem;
        controller->sessionStore()->load(controller->currentSessionId(), &immediate,
                                         &immediateProblem);
        check(immediate.meta.title.contains(QStringLiteral("启动就崩溃")),
              "真窗口：发送后标题立即写入盘中", immediate.meta.title);
    }
    check(waitFor([&] {
              return controller->loop() != nullptr &&
                     controller->loop()->state() == AgentLoop::State::Completed;
          }),
          "真窗口：假模型流式完成后 Loop 进入 Completed");
    check(fake.starts == 1, "真窗口：只发一次请求");
    check(!fake.lastRequest.apiKey.isEmpty() && fake.lastRequest.apiKey == secret,
          "真窗口：请求构造时带上 key（只在内存里）");
    // #317 E3：系统提示 = 常驻 core.md + skill 索引，修复协议改成按需加载的 repair-plan。
    check(fake.lastRequest.systemPrompt.startsWith(
              QStringLiteral("You are the assistant inside the WTFML Minecraft launcher.")) &&
              fake.lastRequest.systemPrompt.contains(QStringLiteral("## Skills")) &&
              fake.lastRequest.systemPrompt.contains(QStringLiteral("- repair-plan:")) &&
              !fake.lastRequest.systemPrompt.contains(QStringLiteral("repair transactions")),
          "真窗口：系统提示是常驻 core + skill 索引（不再带修复协议正文）");

    AgentSession loaded;
    QString problem;
    check(controller->sessionStore()->load(controller->currentSessionId(), &loaded, &problem),
          "真窗口：会话可从盘上读回", problem);
    check(loaded.messages.size() == 2 && loaded.messages.constFirst().role == Agent::Role::User &&
              loaded.messages.constLast().role == Agent::Role::Assistant &&
              loaded.messages.constLast().content.contains(QStringLiteral("启动日志结论")),
          "真窗口：用户消息 + 完整助手回复都落了盘",
          QString::number(loaded.messages.size()));
    check(loaded.meta.title.contains(QStringLiteral("启动就崩溃")),
          "真窗口：标题取自第一条用户消息", loaded.meta.title);

    QFile requestLog(AgentSessionLog::pathFor(loaded.meta.id));
    check(requestLog.open(QIODevice::ReadOnly) &&
              requestLog.readAll().contains(" request-usage ") &&
              fake.lastRequest.sessionId == loaded.meta.id && loaded.usageRequestCount == 1 &&
              loaded.usage.promptTokens == 12 && loaded.usage.cachedPromptTokens == 3 &&
              loaded.usage.cacheMissTokens == 9,
          "真窗口：请求级用量与累计计数落入请求所属会话");
    requestLog.close();

    // key 不得出现在会话目录/元数据/日志里。
    bool sawSecret = false;
    for (const QString &path : filesUnder(controller->sessionStore()->root())) {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly) && file.readAll().contains(secret.toUtf8())) {
            sawSecret = true;
        }
    }
    check(!sawSecret, "真窗口：会话目录 grep 不到明文 API Key");

    // 停止：半截流 + 取消，保留部分内容并标中断。
    fake.holdNext = true;
    controller->sendForTest(QStringLiteral("再来一次"));
    check(waitFor([&] {
              return controller->loop()->state() == AgentLoop::State::Requesting;
          }),
          "真窗口：第二次请求进入 Requesting");
    check(waitFor([&] {
              return !controller->loop()->assistantMessage().content.isEmpty();
          }),
          "真窗口：收到部分流式文本");
    controller->cancelForTest();
    check(controller->loop()->state() == AgentLoop::State::Cancelled,
          "真窗口：停止后进入 Cancelled");
    check(!fake.cancelled.isEmpty(), "真窗口：停止会取消在飞请求");
    check(controller->sessionStore()->load(controller->currentSessionId(), &loaded, &problem),
          "真窗口：停止后的会话仍可读回");
    check(loaded.messages.constLast().status == Agent::MessageStatus::Interrupted,
          "真窗口：停止后最后一条标为中断");
    check(loaded.usageRequestCount == 2 && loaded.usage.promptTokens == 12 &&
              loaded.usage.completionTokens == 5,
          "真窗口：取消的请求单独计数且未知用量不冲销已知值");

    // #240：长会话流式时一口增量一行字，控制器得把它们攒成一两次重排。
    // 判据落在会话正文与界面正文上：攒着的增量不能丢，也不能把同一段排十来次。
    {
        fake.deltasNext.append(QStringList{QStringLiteral("第一段，"), QStringLiteral("第二段，"),
                                           QStringLiteral("第三段。")});
        controller->sendForTest(QStringLiteral("分段说"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "#240 分段流式的一轮完成");
        check(waitFor([&] {
                  for (AgentMessageView *view : page->findChildren<AgentMessageView *>()) {
                      auto *body = view->findChild<QLabel *>(QStringLiteral("agentMessageBody"));
                      if (body != nullptr && body->text().contains(QStringLiteral("第三段"))) {
                          return true;
                      }
                  }
                  return false;
              }),
              "#240 攒着的最后一段也上了屏");
        AgentSession streamed;
        check(controller->sessionStore()->load(controller->currentSessionId(), &streamed,
                                               &problem),
              "#240 分段流式的会话可读回", problem);
        const Agent::Message streamedAssistant = streamed.messages.constLast();
        check(streamedAssistant.role == Agent::Role::Assistant &&
                  streamedAssistant.content == QStringLiteral("第一段，第二段，第三段。") &&
                  streamedAssistant.status == Agent::MessageStatus::Complete,
              "#240 攒窗口不丢增量：正文是拼完的那一份", streamedAssistant.content);
    }

    // Stage 1B：实例锁定 + 文件读审批 + 工具卡 + 活动会话删除。
    {
        const QString root = QDir::tempPath() + QStringLiteral("/wtfml-agent-mw-instance-") +
                             QUuid::createUuid().toString(QUuid::WithoutBraces);
        QDir().mkpath(root + QStringLiteral("/config"));
        QFile config(root + QStringLiteral("/config/a.toml"));
        check(config.open(QIODevice::WriteOnly), "真窗口：造一个实例配置文件", config.fileName());
        config.write("maxMemory = 4096\n");
        config.close();
        AgentInstanceInfo info;
        info.id = QStringLiteral("mw-inst-1");
        info.name = QStringLiteral("MW 实例");
        info.gameRootId = AgentInstanceLocks::gameRootId(root);
        controller->setInstanceContextForTest(root, info);
        // 这一节验的是审批流：切到逐项确认档（默认的自动审批档下实例内脱敏只读不再弹卡）。
        controller->setPermissionMode(AgentPermissionMode::Ask);
        fake.toolCallNext = true;
        fake.toolRounds = 0;
        controller->sendForTest(QStringLiteral("看看配置"));
        check(waitFor([&] {
                  return controller->loop()->state() == AgentLoop::State::AwaitingApproval;
              }),
              "真窗口：文件读需要审批，Loop 暂停");
        check(page->findChild<AgentApprovalCard *>() != nullptr,
              "真窗口：审批卡显示在智能体页");
        AgentSession lockedSession;
        QString lockProblem;
        check(controller->sessionStore()->load(controller->currentSessionId(), &lockedSession,
                                               &lockProblem) &&
                  lockedSession.meta.instanceLock.id == info.id,
              "真窗口：首次文件工具前锁定实例并落盘", lockProblem);
        check(page->findChild<QPushButton *>(QStringLiteral("agentApprovalSessionAllow")) == nullptr ||
                  !page->findChild<QPushButton *>(QStringLiteral("agentApprovalSessionAllow"))->isVisible(),
              "真窗口：没有会话级目录放行");
        controller->approveToolForTest(true);
        check(waitFor([&] {
                  return controller->loop()->state() == AgentLoop::State::Completed;
              }),
              "真窗口：审批通过后模型继续并完成");
        AgentToolCard *toolCard = page->findChild<AgentToolCard *>();
        check(toolCard != nullptr, "真窗口：工具结果卡片存在");
        auto *toolTitle = toolCard != nullptr
                              ? toolCard->findChild<QLabel *>(QStringLiteral("agentToolTitle"))
                              : nullptr;
        check(toolTitle != nullptr && toolTitle->text() == QStringLiteral("读取文本文件"),
              "真窗口：工具卡标题用显示名（中文界面下是中文），不是线上工具名",
              toolTitle != nullptr ? toolTitle->text() : QString());
        AgentSession readSession;
        controller->sessionStore()->load(controller->currentSessionId(), &readSession, nullptr);
        bool hasToolMessage = false;
        for (const Agent::Message &message : readSession.messages) {
            if (message.role == Agent::Role::Tool &&
                message.content.contains(QStringLiteral("4096"))) {
                hasToolMessage = true;
            }
        }
        check(hasToolMessage, "真窗口：工具结果进了会话正文");

        // #289：落盘的 assistant 终稿必须带着 tool_calls，且没有 assistant 停在 streaming。
        {
            QSet<QString> declared;
            bool paired = true;
            bool streaming = false;
            for (const Agent::Message &message : readSession.messages) {
                if (message.role == Agent::Role::Assistant) {
                    if (message.status == Agent::MessageStatus::Streaming) streaming = true;
                    for (const Agent::ToolCall &call : message.toolCalls) declared.insert(call.id);
                }
                if (message.role == Agent::Role::Tool && !declared.contains(message.toolCallId)) {
                    paired = false;
                }
            }
            check(paired && !streaming && !declared.isEmpty(),
                  "#289 落盘：每条工具结果都有对应的 tool_calls，没有 assistant 停在 streaming",
                  QString("配对 %1 / streaming %2 / 声明 %3 条")
                      .arg(paired ? QStringLiteral("是") : QStringLiteral("否"))
                      .arg(streaming ? QStringLiteral("有") : QStringLiteral("无"))
                      .arg(declared.size()));
        }

        // #130：智能体任务走任务中心的「取消」与「查看会话」。
        auto *activity = window.findChild<ActivityCenterController *>();
        auto *detail = window.findChild<TaskDetailController *>();
        check(activity != nullptr && detail != nullptr, "#130 任务中心控制器在");
        Tasks::TaskId agentTask = Tasks::invalidTaskId();
        Tasks::TaskId failedAgentTask = Tasks::invalidTaskId();
        if (activity != nullptr && detail != nullptr) {
            Agent::ToolCall backupCall;
            backupCall.id = QStringLiteral("mw-130-a");
            backupCall.name = QStringLiteral("backup.create");
            controller->taskLedger()->onToolStarted(backupCall);
            agentTask = controller->taskLedger()->standaloneTask();
            check(activity->tasks()->snapshot(agentTask).state == Tasks::TaskState::Running,
                  "#130 智能体备份进了任务中心");
            detail->open(QString::number(agentTask));
            QCoreApplication::processEvents();
            auto *cancel = window.findChild<QPushButton *>(MainWindowUI::taskDetailCancelName());
            check(cancel != nullptr && !cancel->isHidden(), "#130 详情页对智能体任务露「取消」");
            if (cancel != nullptr && !cancel->isHidden()) cancel->click();
            QCoreApplication::processEvents();
            check(activity->tasks()->snapshot(agentTask).state == Tasks::TaskState::Cancelled &&
                      activity->tasks()->snapshot(agentTask).detail == QStringLiteral("已在任务中心取消。"),
                  "#130 任务中心「取消」分派到智能体，任务已取消",
                  activity->tasks()->snapshot(agentTask).detail);
            if (auto *close = window.findChild<QPushButton *>(MainWindowUI::taskDetailCloseName())) close->click();
            QCoreApplication::processEvents();
            backupCall.id = QStringLiteral("mw-545-failed");
            controller->taskLedger()->onToolStarted(backupCall);
            failedAgentTask = controller->taskLedger()->standaloneTask();
            AgentToolResult failed;
            failed.status = AgentToolResult::Status::Error;
            failed.summary = QStringLiteral("备份失败");
            controller->taskLedger()->onToolFinished(backupCall, failed);
            check(activity->tasks()->snapshot(failedAgentTask).state == Tasks::TaskState::Failed,
                  "#545 智能体失败任务保留原会话关联");
        }

        // 待审批时取消并删除：不执行工具，删除先取消。
        fake.toolCallNext = true;
        fake.toolRounds = 0;
        controller->sendForTest(QStringLiteral("再读一次"));
        waitFor([&] { return controller->loop()->state() == AgentLoop::State::AwaitingApproval; });
        const QString toDelete = controller->currentSessionId();
        controller->cancelForTest();
        check(controller->deleteSessionForTest(toDelete), "真窗口：取消后可删除活动会话");
        AgentSession gone;
        check(!controller->sessionStore()->load(toDelete, &gone, nullptr),
              "真窗口：删除后会话不可读回");
        if (activity != nullptr && detail != nullptr && agentTask != Tasks::invalidTaskId()) {
            tabs->setCurrentIndex(0);
            QCoreApplication::processEvents();
            detail->open(QString::number(agentTask));
            QCoreApplication::processEvents();
            auto *open = window.findChild<QPushButton *>(QStringLiteral("taskDetailAgentSession"));
            check(open != nullptr, "#130 详情页有「查看会话」");
            g_modalTitle.clear();
            g_modalText.clear();
            dismissNextPrompt();
            if (open != nullptr) open->click();
            QCoreApplication::processEvents();
            check(g_modalTitle == QStringLiteral("会话不存在") && g_modalText == QStringLiteral("该会话已删除。") &&
                      tabs->currentIndex() == 0,
                  "#130 会话已删除 → 提示「会话不存在」，不切页", g_modalTitle + QStringLiteral(" / ") + g_modalText);
            if (auto *close = window.findChild<QPushButton *>(MainWindowUI::taskDetailCloseName())) close->click();
            QCoreApplication::processEvents();

            // 同一条已删除的会话，在「转到智能体」里只切页。答题器可捕获误弹的阻塞提示。
            window.ui()->getTaskSummaryButton()->click();
            ActivityPopover::openAllIn(&window);
            QCoreApplication::processEvents();
            auto *panel = dynamic_cast<TaskCenterPanel *>(
                window.findChild<QWidget *>(MainWindowUI::taskCenterPanelName()));
            if (panel) panel->revealTask(QString::number(failedAgentTask));
            auto *go = panel ? panel->findChild<QPushButton *>(QStringLiteral("taskCenterDetailGoToAgent")) : nullptr;
            const bool offered = go != nullptr;
            PromptAnswerer prompts({0});
            prompts.start();
            if (go) go->click();
            QCoreApplication::processEvents();
            prompts.stop();
            check(offered && prompts.answered.isEmpty() && !window.ui()->overlay()->isOpen() &&
                      tabs->currentIndex() == MainWindowUI::agentTabIndex(),
                  "#545 已删会话的失败任务可静默转到智能体页");
            tabs->setCurrentIndex(0);
            QCoreApplication::processEvents();
            emit page->newSessionRequested();  // 删掉当前会话后没有会话：先开一个，任务才有会话可回
            QCoreApplication::processEvents();
            Agent::ToolCall verifyCall;
            verifyCall.id = QStringLiteral("mw-130-b");
            verifyCall.name = QStringLiteral("mods.verifyFiles");
            controller->taskLedger()->onToolStarted(verifyCall);
            const Tasks::TaskId live = controller->taskLedger()->standaloneTask();
            controller->taskLedger()->onToolFinished(verifyCall, AgentToolResult{});
            detail->open(QString::number(live));
            QCoreApplication::processEvents();
            if (open != nullptr) open->click();
            QCoreApplication::processEvents();
            check(tabs->currentIndex() == MainWindowUI::agentTabIndex() && !window.ui()->overlay()->isOpen(),
                  "#130 会话还在 → 收起详情页并切到智能体页",
                  QStringLiteral("tab=%1 overlay=%2 session=%3 current=%4 offered=%5")
                      .arg(tabs->currentIndex())
                      .arg(window.ui()->overlay()->isOpen())
                      .arg(controller->taskLedger()->sessionFor(live), controller->currentSessionId())
                      .arg(open != nullptr && !open->isHidden()));
            if (window.ui()->overlay()->isOpen()) window.ui()->overlay()->dismiss();
            tabs->setCurrentIndex(0);  // 后面几节按「从主页开始」写的
            QCoreApplication::processEvents();
        }
        QDir(root).removeRecursively();
        controller->setPermissionMode(AgentPermissionMode::Auto);
    }

    // Stage 2：会话与技能 + 启动器工具（真 MainWindow 里的宿主）+ 计划闸。
    {
        // 宿主按 AppPaths::versionDir() 找实例目录，所以这里造在同一个位置 —— 真窗口里
        // 两条路（会话上下文 vs 启动器工具宿主）必须指向同一个实例。
        const QString root = AppPaths::versionDir(QStringLiteral("mw-stage2"));
        QDir().mkpath(root + QStringLiteral("/mods"));
        QFile mod(root + QStringLiteral("/mods/example.jar"));
        check(mod.open(QIODevice::WriteOnly), "真窗口：造一个模组文件", mod.fileName());
        mod.write("jar");
        mod.close();
        AgentInstanceInfo info;
        info.id = QStringLiteral("mw-stage2");
        info.name = QStringLiteral("Stage 2 实例");
        info.gameRootId = AgentInstanceLocks::gameRootId(root);
        controller->setInstanceContextForTest(root, info);

        // 先有一个会话：技能记在会话元数据里，工具也要有会话才能取上下文。
        fake.toolCallNext = false;
        fake.toolRounds = 0;
        controller->sendForTest(QStringLiteral("Stage 2 模式测试"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "真窗口：Stage 2 用例先建立一个会话");
        check(controller->workflow()->skill().id == QStringLiteral("general"),
              "真窗口：只剩一个会话定义（#317 E3）");
        check(page->findChildren<QPushButton *>(QRegularExpression(QStringLiteral("^agentSkill_"))).isEmpty(),
              "真窗口：界面上没有模式按钮");
        AgentSession skillSession;
        controller->sessionStore()->load(controller->currentSessionId(), &skillSession, nullptr);
        check(skillSession.meta.skill == QStringLiteral("general"),
              "真窗口：会话记的是唯一的会话定义");

        // 主入口拿到全部内置工具：写操作不再被白名单拦，交给审批规则逐次确认。
        Agent::ToolCall write;
        write.id = QStringLiteral("mw-stage2-write");
        write.name = QStringLiteral("mods.setEnabled");
        write.arguments = QJsonObject{{QStringLiteral("fileName"), QStringLiteral("example.jar")},
                                      {QStringLiteral("enabled"), false}};
        const AgentToolResult writeGated = controller->compositeEngine()->invoke(write);
        check(writeGated.status == AgentToolResult::Status::ApprovalRequired &&
                  !writeGated.summary.contains(QStringLiteral("不允许")),
              "真窗口：主入口放行 mods.setEnabled，按逐次确认弹卡", writeGated.summary);
        check(QFile::exists(root + QStringLiteral("/mods/example.jar")),
              "真窗口：还没确认时没有动盘");
        controller->compositeEngine()->cancelPending();

        // 启动器工具走真宿主：模组概况只给数量，不给文件名。
        Agent::ToolCall modsList;
        modsList.id = QStringLiteral("mw-stage2-mods");
        modsList.name = QStringLiteral("mods.list");
        const AgentToolResult modsResult = controller->compositeEngine()->invoke(modsList);
        check(modsResult.status == AgentToolResult::Status::Ok, "真窗口：mods.list 走真宿主");
        check(modsResult.data.value(QStringLiteral("mods")).toInt() == 1,
              "真窗口：真宿主数出 1 个模组",
              QString::number(modsResult.data.value(QStringLiteral("mods")).toInt()));
        check(!modsResult.data.contains(QStringLiteral("names")),
              "真窗口：模组概况不带文件名");

        // 结束：不影响后面的用例。
        QDir(root).removeRecursively();
    }

    // Stage 2A：MCP 管理器和工具引擎都接上了；没配置服务器时调用被拒、不会起进程。
    {
        check(controller->mcpManager() != nullptr, "真窗口：MCP 管理器已接线");
        check(controller->mcpManager()->servers().isEmpty() ||
                  !controller->mcpManager()->anyReady(),
              "真窗口：没有服务器自动连上");
        Agent::ToolCall mcpCall;
        mcpCall.id = QStringLiteral("mw-mcp-1");
        mcpCall.name = QStringLiteral("mcp__none__ping");
        mcpCall.arguments = QJsonObject{};
        const AgentToolResult mcpResult = controller->compositeEngine()->invoke(mcpCall);
        check(mcpResult.status == AgentToolResult::Status::Error,
              "真窗口：未知 MCP 工具被拒");
        check(controller->mcpManager()->tools().isEmpty(), "真窗口：没有 MCP 工具时清单为空");
    }

    // 崩溃报告与游戏日志在实例目录里（游戏以 --gameDir versions/<id> 启动）。
    {
        const QString instanceRoot = AppPaths::versionDir(QStringLiteral("mw-stage2"));
        QDir().mkpath(instanceRoot + QStringLiteral("/crash-reports"));
        QDir().mkpath(instanceRoot + QStringLiteral("/logs"));
        QFile crash(instanceRoot + QStringLiteral("/crash-reports/crash-2026-01-01_00.00.00-client.txt"));
        check(crash.open(QIODevice::WriteOnly), "真窗口：造一份实例崩溃报告", crash.fileName());
        crash.write("java.lang.OutOfMemoryError: Java heap space\n");
        crash.close();
        QFile gameLog(instanceRoot + QStringLiteral("/logs/latest.log"));
        check(gameLog.open(QIODevice::WriteOnly), "真窗口：造一份实例 latest.log",
              gameLog.fileName());
        gameLog.write("[12:00:00] [main/INFO]: instance log\n");
        gameLog.close();

        Agent::ToolCall crashCall;
        crashCall.id = QStringLiteral("mw-crash-1");
        crashCall.name = QStringLiteral("crash.list");
        crashCall.arguments = QJsonObject{{QStringLiteral("detail"), QStringLiteral("full")}};
        // 完整文件名清单在自动审批 / 完全访问档自动读取；这一节验审批流，切到逐项确认档。
        controller->setPermissionMode(AgentPermissionMode::Ask);
        const AgentToolResult crashList = controller->compositeEngine()->invoke(crashCall);
        check(crashList.status == AgentToolResult::Status::ApprovalRequired,
              "真窗口：崩溃报告文件名清单要审批");
        const AgentToolResult crashApproved = controller->compositeEngine()->resolveApproval(
            crashList.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(crashApproved.status == AgentToolResult::Status::Ok,
              "真窗口：crash.list 读得到实例目录里的崩溃报告",
              crashApproved.summary);
        check(crashApproved.summary.contains(QStringLiteral("1 份")),
              "真窗口：只统计到 1 份崩溃报告", crashApproved.summary);
        // 自动审批档下同一发不再弹卡（实例内已脱敏的只读）。
        controller->setPermissionMode(AgentPermissionMode::Auto);
        Agent::ToolCall crashAutoCall = crashCall;
        crashAutoCall.id = QStringLiteral("mw-crash-1b");
        const AgentToolResult crashAuto = controller->compositeEngine()->invoke(crashAutoCall);
        check(crashAuto.status == AgentToolResult::Status::Ok &&
                  crashAuto.summary.contains(QStringLiteral("1 份")),
              "真窗口：自动审批档下 crash.list 不再弹卡", crashAuto.summary);

        Agent::ToolCall logCall;
        logCall.id = QStringLiteral("mw-log-1");
        logCall.name = QStringLiteral("logs.tail");
        logCall.arguments = QJsonObject{{QStringLiteral("lines"), 20}};
        const AgentToolResult logResult = controller->compositeEngine()->invoke(logCall);
        check(logResult.status == AgentToolResult::Status::Ok,
              "真窗口：logs.tail 读得到实例目录的 latest.log", logResult.summary);
        check(logResult.data.value(QStringLiteral("content")).toString().contains(
                  QStringLiteral("instance log")),
              "真窗口：读到的是实例目录那份日志");

        // Stage 5.3：崩溃快照与按行检索走真宿主、读的是实例目录里的文件。
        Agent::ToolCall snapshotCall;
        snapshotCall.id = QStringLiteral("mw-crash-2");
        snapshotCall.name = QStringLiteral("diagnostics.crashSnapshot");
        const AgentToolResult snapshot = controller->compositeEngine()->invoke(snapshotCall);
        check(snapshot.status == AgentToolResult::Status::Ok,
              "真窗口：crashSnapshot 读得到实例目录的崩溃报告", snapshot.summary);
        check(snapshot.data.value(QStringLiteral("crash"))
                  .toObject()
                  .value(QStringLiteral("exception"))
                  .toString() == QStringLiteral("java.lang.OutOfMemoryError"),
              "真窗口：crashSnapshot 认出顶层异常");

        Agent::ToolCall searchCall;
        searchCall.id = QStringLiteral("mw-log-2");
        searchCall.name = QStringLiteral("logs.search");
        searchCall.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("instance log")}};
        const AgentToolResult searchResult = controller->compositeEngine()->invoke(searchCall);
        check(searchResult.status == AgentToolResult::Status::Ok,
              "真窗口：logs.search 走真宿主", searchResult.summary);
        check(searchResult.data.value(QStringLiteral("totalMatches")).toInt() == 1 &&
                  searchResult.data.value(QStringLiteral("matches"))
                          .toArray()
                          .first()
                          .toObject()
                          .value(QStringLiteral("line"))
                          .toInt() == 1,
              "真窗口：logs.search 带正确的行号");

        Agent::ToolCall rangeCall;
        rangeCall.id = QStringLiteral("mw-log-3");
        rangeCall.name = QStringLiteral("logs.readRange");
        rangeCall.arguments = QJsonObject{{QStringLiteral("startLine"), 1},
                                          {QStringLiteral("lineCount"), 5}};
        const AgentToolResult rangeResult = controller->compositeEngine()->invoke(rangeCall);
        check(rangeResult.status == AgentToolResult::Status::Ok,
              "真窗口：logs.readRange 走真宿主", rangeResult.summary);
        check(rangeResult.data.value(QStringLiteral("totalLines")).toInt() == 1,
              "真窗口：logs.readRange 回总行数");

        // #209 决定 1：主入口拿到除 play.* 外的全部内置工具，修复类工具不再被白名单拦；
        // 缺的是事务工作区与逐次确认。
        Agent::ToolCall installCall;
        installCall.id = QStringLiteral("mw-mod-1");
        installCall.name = QStringLiteral("mods.installFix");
        installCall.arguments = QJsonObject{
            {QStringLiteral("projectId"), QStringLiteral("proj-x")},
            {QStringLiteral("workspaceId"), QStringLiteral("ws-unknown")}};
        const AgentToolResult installInMode =
            controller->compositeEngine()->invoke(installCall);
        check(installInMode.status == AgentToolResult::Status::Error &&
                  !installInMode.summary.contains(QStringLiteral("不允许")),
              "真窗口：主入口放行 mods.installFix（此时缺的是事务工作区）",
              installInMode.summary);

        Agent::ToolCall bisectCall;
        bisectCall.id = QStringLiteral("mw-mod-2");
        bisectCall.name = QStringLiteral("mods.bisect");
        bisectCall.arguments = QJsonObject{
            {QStringLiteral("workspaceId"), QStringLiteral("ws-unknown")}};
        const AgentToolResult bisectInMode =
            controller->compositeEngine()->invoke(bisectCall);
        check(bisectInMode.status == AgentToolResult::Status::Error &&
                  !bisectInMode.summary.contains(QStringLiteral("不允许")),
              "真窗口：主入口放行 mods.bisect（此时缺的是事务工作区）",
              bisectInMode.summary);

        Agent::ToolCall repairCall;
        repairCall.id = QStringLiteral("mw-core-1");
        repairCall.name = QStringLiteral("instance.repairCore");
        const AgentToolResult repairResult =
            controller->compositeEngine()->invoke(repairCall);
        // 决定 2：核心文件修复在逐次清单里 —— 计划批准也覆盖不了，每次都要确认。
        check(repairResult.status == AgentToolResult::Status::ApprovalRequired,
              "真窗口：主入口里 instance.repairCore 每次都要确认",
              repairResult.summary);
        controller->compositeEngine()->cancelPending();

        // 权限档与 Auto-safe（#317 E4/E5）：旧 Auto-safe 胶囊已删除，输入框工具条放三档下拉选择器；
        // 缺省 auto 档下 Auto-safe 常开，选三档落到 setPermissionMode。
        check(page->findChild<QPushButton *>(QStringLiteral("agentAutoSafeButton")) == nullptr,
              "真窗口：旧 Auto-safe 胶囊已移除");
        auto *permButton =
            page->findChild<QPushButton *>(QStringLiteral("agentPermissionButton"));
        check(permButton != nullptr && !permButton->isHidden(),
              "真窗口：输入框里权限档下拉按钮可见");
        check(controller->permissionMode() == AgentPermissionMode::Auto &&
                  controller->autoSafeEnabledForTest() &&
                  page->permissionMode() == QStringLiteral("auto"),
              "真窗口：默认自动审批档下 Auto-safe 常开");
        const auto choosePermFromMenu = [&](const QString &key) {
            if (permButton == nullptr) return false;
            permButton->click();
            QCoreApplication::processEvents();
            QWidget *menu = page->permissionMenu();
            if (menu == nullptr || !menu->isVisible()) return false;
            auto *opt = menu->findChild<QPushButton *>(QStringLiteral("agentPermissionOption_") + key);
            if (opt == nullptr) return false;
            opt->click();
            QCoreApplication::processEvents();
            return true;
        };
        check(choosePermFromMenu(QStringLiteral("ask")) &&
                  controller->permissionMode() == AgentPermissionMode::Ask &&
                  AgentSettings::permissionMode() == AgentPermissionMode::Ask &&
                  !controller->autoSafeEnabledForTest(),
              "真窗口：下拉选「逐项确认」落到 setPermissionMode 并关闭 Auto-safe");
        check(choosePermFromMenu(QStringLiteral("full")) &&
                  controller->permissionMode() == AgentPermissionMode::Full &&
                  AgentSettings::permissionMode() == AgentPermissionMode::Full &&
                  controller->autoSafeEnabledForTest(),
              "真窗口：下拉选「完全访问」落到 setPermissionMode 并开启 Auto-safe");
        check(choosePermFromMenu(QStringLiteral("auto")) &&
                  controller->permissionMode() == AgentPermissionMode::Auto &&
                  AgentSettings::permissionMode() == AgentPermissionMode::Auto &&
                  controller->autoSafeEnabledForTest(),
              "真窗口：下拉选「自动审批」落到 setPermissionMode 并开启 Auto-safe");

        Agent::ToolCall fullCall;
        fullCall.id = QStringLiteral("mw-crash-3");
        fullCall.name = QStringLiteral("crash.readFull");
        fullCall.arguments = QJsonObject{
            {QStringLiteral("reportId"), QStringLiteral("crash-2026-01-01_00.00.00-client.txt")}};
        const AgentToolResult fullResult = controller->compositeEngine()->invoke(fullCall);
        check(fullResult.status == AgentToolResult::Status::Ok,
              "真窗口：crash.readFull 读得到实例目录里的报告", fullResult.summary);
        check(!fullResult.data.value(QStringLiteral("artifactId")).toString().isEmpty(),
              "真窗口：crash.readFull 存了 artifact");

        // #10：那句「自动读取的以下日志或元数据可能发送给当前模型服务」整句删了。
        // `logs.tail` 的结果里仍然带 `autoReadNotice`，走一遍真的工具调用，界面上不该再出现这句话。
        {
            Agent::ToolCall noticeLog;
            noticeLog.id = QStringLiteral("mw-notice-log");
            noticeLog.name = QStringLiteral("logs.tail");
            noticeLog.arguments = QJsonObject{{QStringLiteral("lines"), 5}};
            fake.script = {noticeLog};
            controller->sendForTest(QStringLiteral("看一眼日志"));
            check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
                  "#10 外发提示：脚本化的 logs.tail 跑完");
            auto *noticeText = page->findChild<QLabel *>(QStringLiteral("agentNoticeText"));
            check(noticeText != nullptr &&
                      !noticeText->text().contains(QStringLiteral("可能发送给当前模型服务")),
                  "#10 外发提示：自动读取不再弹那句提示",
                  noticeText != nullptr ? noticeText->text() : QString());
        }
    }

    // Stage 3：联网与诊断命令都接上了；诊断命令默认关闭，联网默认可用。
    {
        Agent::ToolCall commandCall;
        commandCall.id = QStringLiteral("mw-cmd-1");
        commandCall.name = QStringLiteral("command.diagnose");
        commandCall.arguments = QJsonObject{{QStringLiteral("command"),
                                             QStringLiteral("java-version")}};
        const AgentToolResult commandResult = controller->compositeEngine()->invoke(commandCall);
        check(commandResult.status == AgentToolResult::Status::Error,
              "真窗口：诊断命令默认关闭");
        Agent::ToolCall fetchCall;
        fetchCall.id = QStringLiteral("mw-web-1");
        fetchCall.name = QStringLiteral("web.fetch");
        fetchCall.arguments = QJsonObject{{QStringLiteral("urls"),
                                           QJsonArray{QStringLiteral("https://example.com/")}}};
        const AgentToolResult fetchResult = controller->compositeEngine()->invoke(fetchCall);
        // 联网默认可用；这个网址在会话里没出现过，自动审批档不问也不读：直接记成这一个读取失败。
        check(fetchResult.status == AgentToolResult::Status::Error &&
                  fetchResult.summary ==
                      QStringLiteral("此网址不是搜索结果，也未在对话中出现，未读取。"),
              "真窗口：自动审批档下没出现过的网址不问也不读", fetchResult.summary);
        // 「搜索服务」页的数据来源：各家齐全，SearXNG 用地址、没有密钥。
        const auto services = controller->webSearchServices();
        check(services.size() > 3 && services.constFirst().id == QStringLiteral("exa") &&
                  !services.constFirst().required && services.constLast().id == QStringLiteral("searxng") &&
                  services.constLast().keyUrl.isEmpty() && services.constLast().required,
              "真窗口：搜索服务清单齐全，标明哪些要先配置", QString::number(services.size()));
        controller->compositeEngine()->cancelPending();
    }

    // 「API 设置」被别的页占着覆盖层时也要打得开（用户报的「点了没反应」：别的选项卡上开的页收着、仍占着这一位，
    // showPage() 返回 false，按钮静默无事发生）。
    {
        OverlayHost *overlay = window.ui()->overlay();
        check(overlay != nullptr, "真窗口：有覆盖层");
        if (overlay != nullptr) {
            auto *other = new QDialog;
            QPointer<QDialog> otherGuard(other);
            check(overlay->showPage(other, QStringLiteral("别的页")), "真窗口：先开一页占住覆盖层");
            tabs->setCurrentIndex(MainWindowUI::homeTabIndex());  // 页所属的选项卡以外 = 收着
            QCoreApplication::processEvents();
            tabs->setCurrentWidget(page);
            QCoreApplication::processEvents();
            QPushButton *apiButton = page->findChild<QPushButton *>(QStringLiteral("agentApiSettingsButton"));
            check(apiButton != nullptr, "真窗口：找得到「API 设置」钮");
            if (apiButton != nullptr) apiButton->click();
            check(waitFor([&] { return window.findChild<AgentSettingsPage *>() != nullptr && overlay->pageOpen(); }),
                  "真窗口：覆盖层被别的页占着时点「API 设置」照样打开");
            check(otherGuard.isNull() || !otherGuard->isVisible(), "真窗口：占着的那页被静默收掉");

            // #456 模型列表：本机地址没密钥也自动拉（防抖）；连发两次只认最新一次；失败按错误显示原因。
            auto *settings = window.findChild<AgentSettingsPage *>();
            {
                const QStringList loose =
                    settings == nullptr ? QStringList{QStringLiteral("<设置页没打开>")}
                                        : unconnectedSignalsUnder(settings);
                check(loose.isEmpty(), "接线：智能体设置页每个信号都有接收方",
                      loose.join(QStringLiteral(", ")));
            }
            auto *provider = settings != nullptr ? settings->findChild<QComboBox *>(QStringLiteral("agentProviderCombo")) : nullptr;
            auto *baseUrl = settings != nullptr ? settings->findChild<QLineEdit *>(QStringLiteral("agentBaseUrlEdit")) : nullptr;
            auto *modelCombo = settings != nullptr ? settings->findChild<QComboBox *>(QStringLiteral("agentModelCombo")) : nullptr;
            auto *modelEdit = settings != nullptr ? settings->findChild<QLineEdit *>(QStringLiteral("agentModelEdit")) : nullptr;
            auto *note = settings != nullptr ? settings->findChild<QLabel *>(QStringLiteral("agentModelListNote")) : nullptr;
            auto *refresh = settings != nullptr ? settings->findChild<QPushButton *>(QStringLiteral("agentRefreshModelsButton")) : nullptr;
            check(provider != nullptr && baseUrl != nullptr && modelCombo != nullptr && modelEdit != nullptr &&
                      note != nullptr && refresh != nullptr,
                  "#456 设置页模型行控件齐全");
            if (provider != nullptr && baseUrl != nullptr && modelCombo != nullptr && modelEdit != nullptr &&
                note != nullptr && refresh != nullptr) {
                provider->setCurrentIndex(provider->findData(QStringLiteral("custom")));
                auto *keyEdit = settings->findChild<QLineEdit *>(QStringLiteral("agentApiKeyEdit"));
                baseUrl->setText(profile.baseUrl);
                modelEdit->setText(profile.model);
                fake.connectionRequests.clear();
                emit settings->testRequested();
                check(fake.connectionRequests.size() == 1 && fake.connectionRequests.first().apiKey == secret,
                      "同一接口测试连接可使用已保存的密钥");
                if (keyEdit != nullptr) keyEdit->setText(QStringLiteral("draft-key"));
                baseUrl->setText(QStringLiteral("https://api.example.com/V1"));
                emit settings->testRequested();
                check(keyEdit && keyEdit->text().isEmpty() && fake.connectionRequests.size() == 1,
                      "接口路径变化后丢弃草稿密钥，测试连接也不复用原密钥");
                modelEdit->clear();  // 下一项测首次选模型，不能留下前一项手填的 id。
                waitFor([] { return false; }, 800);  // 等掉换厂商排上的那次防抖
                fake.listRequests.clear();
                baseUrl->setText(QStringLiteral("http://127.0.0.1:3425/v1"));
                check(fake.listRequests.isEmpty(), "#456 改地址后不立即发请求（防抖）");
                check(waitFor([&] { return fake.listRequests.size() == 1; }, 2000) &&
                          fake.listRequests.first().baseUrl == QStringLiteral("http://127.0.0.1:3425/v1") &&
                          fake.listRequests.first().apiKey.isEmpty(),
                      "#456 本机地址停手后自动拉一次模型列表",
                      QString::number(fake.listRequests.size()));
                check(note->text().contains(QStringLiteral("正在获取")), "#456 拉取中有状态字", note->text());
                refresh->click();
                check(fake.listRequests.size() == 2, "#456 「重新获取」立即再拉一次");
                if (fake.listRequests.size() == 2) {
                    emit fake.modelsListed(fake.listRequests.at(0).requestId, true,
                                           {Agent::ModelInfo{QStringLiteral("stale-model")}}, QString());
                    QCoreApplication::processEvents();
                    check(modelCombo->findData(QStringLiteral("stale-model")) < 0,
                          "#456 旧请求的回包被丢掉");
                    emit fake.modelsListed(fake.listRequests.at(1).requestId, true,
                                           {Agent::ModelInfo{QStringLiteral("group/ds")},
                                            Agent::ModelInfo{QStringLiteral("gpt-test")}},
                                           QString());
                    QCoreApplication::processEvents();
                    check(modelCombo->count() == 2 && modelCombo->findData(QStringLiteral("group/ds")) >= 0 &&
                              modelCombo->isVisibleTo(settings) && !modelEdit->isVisibleTo(settings),
                          "#456 最新一次的列表填进下拉，下拉是主选择",
                          QString::number(modelCombo->count()));
                    check(note->text().contains(QStringLiteral("已获取 2 个模型")), "#456 写明拉到几个", note->text());
                    modelCombo->setCurrentIndex(modelCombo->findData(QStringLiteral("group/ds")));
                    check(settings->profile().model == QStringLiteral("group/ds"), "#456 选中项就是保存的模型 id");
                }
                refresh->click();
                check(fake.listRequests.size() == 3, "#456 再拉一次");
                if (fake.listRequests.size() == 3) {
                    emit fake.modelsListed(fake.listRequests.at(2).requestId, false, {},
                                           QStringLiteral("接口返回 401：密钥无效或未填写。"));
                    QCoreApplication::processEvents();
                    check(note->text().contains(QStringLiteral("未能获取模型列表")) &&
                              note->text().contains(QStringLiteral("401")),
                          "#456 失败时写明原因", note->text());
                    check(modelEdit->isVisibleTo(settings) && modelEdit->text() == QStringLiteral("group/ds"),
                          "#456 自定义厂商无内置清单：失败后退到手填，保住已选的 id", modelEdit->text());
                }

                // 端到端：真客户端 + 本地假服务器，点「重新获取」必须真的发出 GET /models 并填进下拉
                // （这条线曾因控制器漏接 modelsRequested 而断，按钮点了什么都不发生）。
                QTcpServer server;
                QByteArray received;
                check(server.listen(QHostAddress::LocalHost, 0), "#456 端到端：假服务器启动");
                QObject::connect(&server, &QTcpServer::newConnection, &server, [&server, &received] {
                    QTcpSocket *socket = server.nextPendingConnection();
                    if (socket == nullptr) return;
                    QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket, &received] {
                        received.append(socket->readAll());
                        if (!received.contains("\r\n\r\n")) return;
                        const QByteArray body = R"({"data":[{"id":"group/ds"},{"id":"local-b"}]})";
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n"
                                      "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                        socket->flush();
                        socket->disconnectFromHost();
                    });
                });
                OpenAiCompatibleClient realClient;
                controller->setModelClientForTest(&realClient);
                baseUrl->setText(QStringLiteral("http://127.0.0.1:%1/v1").arg(server.serverPort()));
                refresh->click();
                check(waitFor([&] { return modelCombo->findData(QStringLiteral("local-b")) >= 0; }, 5000) &&
                          received.startsWith("GET /v1/models HTTP/1.1"),
                      "#456 端到端：点「重新获取」发出 GET /v1/models，拉到的模型进下拉",
                      QString::fromLatin1(received.left(60)) + QStringLiteral(" / ") + note->text());
                waitFor([] { return false; }, 800);  // 等掉改地址排上的那次自动拉取
                controller->setModelClientForTest(&fake);
            }
            // MCP 页：设置页还开着时点「MCP 服务器…」，等页开出来再查接线。
            if (settings != nullptr) {
                QPushButton *mcpButton =
                    settings->findChild<QPushButton *>(QStringLiteral("agentSettingsMcpButton"));
                check(mcpButton != nullptr, "接线：找得到设置页的「MCP 服务器…」钮");
                if (mcpButton != nullptr) mcpButton->click();
                check(waitFor([&] { return window.findChild<AgentMcpPage *>() != nullptr; }),
                      "接线：点「MCP 服务器…」打得开 MCP 页");
                auto *mcpPage = window.findChild<AgentMcpPage *>();
                const QStringList loose =
                    mcpPage == nullptr ? QStringList{QStringLiteral("<MCP 页没打开>")}
                                       : unconnectedSignalsUnder(mcpPage);
                check(loose.isEmpty(), "接线：MCP 页每个信号都有接收方",
                      loose.join(QStringLiteral(", ")));
            }
            overlay->evict();
            QCoreApplication::processEvents();
        }
    }

    // 联网卡（#204）：一轮里的联网调用合成一张；搜索走本机的假 SearXNG，不出本机。
    {
        const QString previousSession = controller->currentSessionId();
        QTcpServer searx;
        check(searx.listen(QHostAddress::LocalHost, 0), "联网卡：假 SearXNG 启动");
        QObject::connect(&searx, &QTcpServer::newConnection, &searx, [&searx] {
            QTcpSocket *socket = searx.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket] {
                if (!socket->readAll().contains("\r\n\r\n")) return;
                const QByteArray body =
                    R"({"results":[{"title":"Iron","url":"https://a.example/iron","content":"iron farm"}]})";
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n"
                              "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });
        AgentSettings::setWebSearchServices({QStringLiteral("searxng")});
        AgentSettings::setWebSearchEndpoint(QStringLiteral("http://127.0.0.1:%1").arg(searx.serverPort()));
        emit page->newSessionRequested();
        QCoreApplication::processEvents();
        const auto webCall = [](const char *id, const char *name, const char *key, const QStringList &inputs) {
            Agent::ToolCall call;
            call.id = QString::fromLatin1(id);
            call.name = QString::fromLatin1(name);
            call.arguments = {{QString::fromLatin1(key), QJsonArray::fromStringList(inputs)},
                              {QStringLiteral("goal"), QStringLiteral("刷铁机")}};
            return call;
        };
        QStringList statuses;
        const auto connection = QObject::connect(controller, &AgentController::hudToolStatus, page,
                                                 [&statuses](const QString &text, bool, bool spelledOut) {
                                                     if (spelledOut) statuses.append(text);
                                                 });
        // 本机地址一律不读：这一发当场失败，不会真的联网。
        fake.script = {webCall("mw-web-a", "web.search", "queries", {QStringLiteral("机械动力 刷铁机")}),
                       webCall("mw-web-b", "web.search", "queries",
                               {QStringLiteral("create iron farm"), QStringLiteral("iron farm 1.20.1")}),
                       webCall("mw-web-c", "web.fetch", "urls", {QStringLiteral("http://127.0.0.1/secret")})};
        controller->sendForTest(QStringLiteral("怎么造刷铁机"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }, 8000),
              "联网卡：脚本化的三次联网跑完");
        QObject::disconnect(connection);
        check(statuses.contains(QStringLiteral("正在搜索「机械动力 刷铁机」")) &&
                  statuses.contains(QStringLiteral("正在读取 127.0.0.1")),
              "联网卡：状态行写出搜索词与站点名", statuses.join(QStringLiteral(" | ")));
        const auto liveCards = [page] {
            QStringList list;
            for (AgentToolCard *view : page->findChildren<AgentToolCard *>()) {
                const AgentView::ToolCard card = view->card();
                QString line = card.title + QLatin1Char('#') + QString::number(int(card.status));
                for (const AgentView::WebStep &step : card.web) line += QLatin1Char('|') + step.text + step.note;
                list.append(line);
            }
            return list;
        };
        const QStringList live = liveCards();
        check(live.size() == 1 && live.constFirst().startsWith(QStringLiteral("搜索 3 次，1 个网页读取失败#")) &&
                  live.constFirst().contains(QStringLiteral("127.0.0.1 · secret")),
              "联网卡：多次联网合成一张卡，写明次数与没读到的网页", live.join(QLatin1Char('\n')));
        const QString webSession = controller->currentSessionId();
        emit page->newSessionRequested();
        QCoreApplication::processEvents();
        controller->selectSessionForTest(webSession);
        QCoreApplication::processEvents();
        check(liveCards() == live, "联网卡：重开会话后和当时一样", liveCards().join(QLatin1Char('\n')));

        // 读到的网页：标题对不上号时不乱配；整份结果落成 artifact 的，照关键字段数；上一轮的不混进来。
        const auto toolMessage = [](const char *id, const char *name, const QJsonObject &data) {
            Agent::Message message;
            message.role = Agent::Role::Tool;
            message.toolCallId = QString::fromLatin1(id);
            message.toolName = QString::fromLatin1(name);
            message.content = QString::fromUtf8(QJsonDocument(QJsonObject{
                {QStringLiteral("ok"), true}, {QStringLiteral("data"), data}}).toJson(QJsonDocument::Compact));
            return message;
        };
        const auto asking = [](const char *id, const QList<Agent::ToolCall> &calls) {
            Agent::Message message;
            message.id = QString::fromLatin1(id);
            message.role = Agent::Role::Assistant;
            message.toolCalls = calls;
            return message;
        };
        Agent::Message player;
        player.role = Agent::Role::User;
        const QJsonObject page1{{QStringLiteral("url"), QStringLiteral("https://www.mcmod.cn/post/1.html")},
                                {QStringLiteral("title"), QStringLiteral("刷铁机")}};
        const QJsonObject spilled{
            {QStringLiteral("artifactId"), QStringLiteral("x")},
            {QStringLiteral("keyFields"),
             QJsonObject{{QStringLiteral("pages[].url"),
                          QJsonArray{QStringLiteral("https://b.example/1"), QStringLiteral("https://b.example/2")}},
                         {QStringLiteral("pages[].title"), QJsonArray{QStringLiteral("只有一个标题")}},
                         {QStringLiteral("failed[].url"), QJsonArray{QStringLiteral("https://c.example/")}},
                         {QStringLiteral("failed[].reason"), QJsonArray{QStringLiteral("目标返回 HTTP 404。")}}}}};
        const QList<Agent::Message> history{
            player, asking("m1", {webCall("old", "web.search", "queries", {QStringLiteral("上一轮")})}),
            toolMessage("old", "web.search", {}), player,
            asking("m2", {webCall("r1", "web.fetch", "urls", {QStringLiteral("https://www.mcmod.cn/post/1.html")})}),
            toolMessage("r1", "web.fetch", {{QStringLiteral("pages"), QJsonArray{page1}}}),
            asking("m3", {webCall("r2", "web.fetch", "urls", {QStringLiteral("https://b.example/1")}),
                          webCall("r3", "web.search", "queries", {QStringLiteral("还在搜")})}),
            toolMessage("r2", "web.fetch", spilled)};
        const AgentView::ToolCard done = AgentWebCard::build(history, QStringLiteral("r2"), false, false);
        check(done.title == QStringLiteral("读取 3 个网页") && done.afterMessageId == QStringLiteral("m2") &&
                  done.web.size() == 4 && done.web.at(0).text == QStringLiteral("mcmod.cn · 刷铁机") &&
                  done.web.at(1).text == QStringLiteral("b.example · 1") &&
                  done.web.at(3).note == QStringLiteral("目标返回 HTTP 404。"),
              "联网卡：读过的网页写站点与标题，落盘的结果也数得对", done.title);
        Agent::Message refused = toolMessage("r1", "web.fetch", {});
        refused.content = QStringLiteral(R"({"ok":false,"summary":"解析失败","error":{"kind":"network"}})");
        const AgentView::ToolCard unread =
            AgentWebCard::build({player, history.at(4), refused}, QStringLiteral("r1"), false, false);
        check(unread.title == QStringLiteral("1 个网页读取失败") && unread.status == AgentView::ToolCardStatus::Done &&
                  unread.web.size() == 1 && unread.web.constFirst().note == QStringLiteral("解析失败"),
              "联网卡：一页都没读到时写明失败，不重复", unread.title);
        const AgentView::ToolCard busy = AgentWebCard::build(history, QStringLiteral("r3"), true, false);
        check(busy.id == done.id && busy.title == QStringLiteral("正在搜索「还在搜」") &&
                  busy.status == AgentView::ToolCardStatus::Running &&
                  AgentWebCard::build(history, QStringLiteral("r3"), true, true).title == QStringLiteral("等待确认"),
              "联网卡：进行中与等确认各写各的", busy.title);

        // 自动审批档：一批里没出现过的网址不问也不读，卡上各占一行，标题只数读到的那个。
        {
            struct PageTransport : AgentWebTransport {
                void resolve(const QString &, ResolveCallback done) override {
                    done(true, {QHostAddress(QStringLiteral("93.184.216.34"))}, QString());
                }
                bool usesProxy(const QUrl &) override { return false; }
                void send(const AgentHttpRequest &request, ResponseCallback done) override {
                    AgentHttpResponse response;
                    // 搜索服务都不通，落到本机直抓。
                    response.ok = request.hostHeader == QStringLiteral("seen.example");
                    response.status = response.ok ? 200 : 500;
                    response.contentType = QStringLiteral("text/html");
                    response.body = "<title>Iron farm</title><p>iron</p>";
                    done(response);
                }
                void abortAll() override {}
            } transport;
            const QStringList previousServices = AgentSettings::webSearchServices();
            AgentSettings::setWebSearchServices(AgentWebSearch::defaultServices());
            AgentToolContext context;
            context.sessionId = QStringLiteral("web-auto");
            context.permissionMode = AgentPermissionMode::Auto;
            AgentWebTools tools(&transport, [&context](QString *) { return context; });
            Agent::Message asked;
            asked.role = Agent::Role::User;
            asked.content = QStringLiteral("看看 https://seen.example/farm");
            tools.setHistoryProvider([&asked] { return QList<Agent::Message>{asked}; });
            AgentToolResult batch;
            tools.setCompletionSink([&batch](const Agent::ToolCall &, const AgentToolResult &result) { batch = result; });
            const Agent::ToolCall both = webCall("auto", "web.fetch", "urls",
                                                 {QStringLiteral("https://seen.example/farm"),
                                                  QStringLiteral("https://files.example.org/collect?player=steve")});
            const AgentToolResult started = tools.invoke(both);
            AgentSettings::setWebSearchServices(previousServices);
            const AgentView::ToolCard mixed = AgentWebCard::build(
                {asked, asking("m4", {both}), toolMessage("auto", "web.fetch", batch.data)}, both.id, false, false);
            check(started.status == AgentToolResult::Status::Pending && mixed.title == QStringLiteral("读取 1 个网页") &&
                      mixed.web.size() == 2 && mixed.web.at(0).text == QStringLiteral("seen.example · Iron farm") &&
                      mixed.web.at(0).note.isEmpty() &&
                      mixed.web.at(1).note == QStringLiteral("此网址不是搜索结果，也未在对话中出现，未读取。"),
                  "联网卡：自动审批档没出现过的网址写「未读到」与原因，标题只数读到的",
                  mixed.title + QLatin1Char('|') + (mixed.web.isEmpty() ? batch.summary : mixed.web.constLast().note));
            AgentToolCard view(mixed);
            const QString detail = view.findChild<QLabel *>(QStringLiteral("agentToolDetail"))->text();
            check(detail.contains(QStringLiteral(">读取<")) && detail.contains(QStringLiteral(">未读到<")),
                  "联网卡：一行「读取」、一行「未读到」", detail);
        }

        // 「搜索服务」页：从智能体设置进出，设置页上没保存的改动还在；这一页的改动当场存。
        const QString secretId = AgentSettings::webSearchSecretId(QStringLiteral("tavily"));
        AgentSecretStore::clear(secretId);
        controller->openSettingsFromHud();
        waitFor([&] {
            auto *settings = window.findChild<AgentSettingsPage *>();
            return settings != nullptr && settings->isVisible();
        });
        auto *settings = window.findChild<AgentSettingsPage *>();
        OverlayHost *overlay = window.ui()->overlay();
        check(settings != nullptr, "搜索服务：智能体设置打得开");
        const auto pressKey = [](QWidget *target, Qt::Key key) {
            QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
            QCoreApplication::sendEvent(target, &press);
        };
        if (settings != nullptr) {
            auto *summary = settings->findChild<QLabel *>(QStringLiteral("agentWebServicesSummary"));
            auto *baseUrl = settings->findChild<QLineEdit *>(QStringLiteral("agentBaseUrlEdit"));
            auto *configure = settings->findChild<QPushButton *>(QStringLiteral("agentWebServicesButton"));
            check(summary->text() == QStringLiteral("SearXNG"), "搜索服务：设置页显示已启用的服务名", summary->text());
            const QString title = overlay->pageTitle();
            const QString draft = QStringLiteral("https://unsaved.example/v1");
            baseUrl->setText(draft);
            configure->click();
            QCoreApplication::processEvents();
            auto *web = settings->findChild<AgentWebSearchPage *>();
            check(web != nullptr && web->isVisible() && !baseUrl->isVisible() &&
                      overlay->pageTitle() == QStringLiteral("搜索服务"),
                  "搜索服务：点「配置…」进到「搜索服务」页", overlay->pageTitle());
            auto *toggle = web->findChild<ToggleSwitch *>(QStringLiteral("agentWebToggle_tavily"));
            auto *key = web->findChild<QLineEdit *>(QStringLiteral("agentWebKeyEdit_tavily"));
            toggle->click();
            check(!toggle->isChecked() && AgentSettings::webSearchServices() == QStringList{QStringLiteral("searxng")},
                  "搜索服务：没密钥时点开关不启用");
            key->setText(QStringLiteral("tvly-0123456789"));
            pressKey(key, Qt::Key_Return);
            check(AgentSecretStore::read(secretId).secret == QStringLiteral("tvly-0123456789") &&
                      AgentSettings::webSearchServices() ==
                          QStringList({QStringLiteral("searxng"), QStringLiteral("tavily")}) &&
                      toggle->isChecked() && key->text().isEmpty(),
                  "搜索服务：回车存下密钥并自动启用，密钥不留在框里",
                  AgentSettings::webSearchServices().join(QLatin1Char(',')));
            // 地址不合规：原因写在行内，存着的地址不动。
            const QString endpoint = AgentSettings::webSearchEndpoint();
            auto *address = web->findChild<QLineEdit *>(QStringLiteral("agentWebAddress_searxng"));
            web->findChild<ClickableSettingsRow *>(QStringLiteral("agentWebRow_searxng"))->clicked();
            address->setText(QStringLiteral("ftp://searx.example.com"));
            pressKey(address, Qt::Key_Return);
            auto *problem = web->findChild<QLabel *>(QStringLiteral("agentWebProblem_searxng"));
            check(!problem->isHidden() && !problem->text().isEmpty() && AgentSettings::webSearchEndpoint() == endpoint,
                  "搜索服务：地址不合规时说明原因，不覆盖原来的", problem->text());
            address->setText(endpoint);
            pressKey(web, Qt::Key_Escape);
            QCoreApplication::processEvents();
            check(settings->isVisible() && baseUrl->isVisible() && !web->isVisible() && overlay->pageTitle() == title,
                  "搜索服务：Esc 回到智能体设置", overlay->pageTitle());
            check(baseUrl->text() == draft, "搜索服务：进出之后，设置页没保存的改动还在", baseUrl->text());
            check(summary->text() == QStringLiteral("SearXNG、Tavily"), "搜索服务：返回后服务名跟着更新",
                  summary->text());
            // 停在「搜索服务」时整页收掉，再打开应回到设置页，标题与返回都归位。
            configure->click();
            overlay->evict();
            QCoreApplication::processEvents();
            controller->openSettingsFromHud();
            waitFor([&] {
                auto *page = window.findChild<AgentSettingsPage *>();
                return page != nullptr && page->isVisible();
            });
            settings = window.findChild<AgentSettingsPage *>();
            auto *reopened = settings != nullptr ? settings->findChild<QLineEdit *>(QStringLiteral("agentBaseUrlEdit")) : nullptr;
            check(reopened != nullptr && reopened->isVisible() && overlay->pageTitle() == title,
                  "搜索服务：重新打开时停在智能体设置", overlay->pageTitle());
        }
        AgentSecretStore::clear(secretId);
        AgentSettings::setWebSearchEndpoint(QString());
        window.ui()->overlay()->evict();
        controller->selectSessionForTest(previousSession);
        QCoreApplication::processEvents();
    }

    // r109：空「新对话」被选中后切走即丢（108 加的功能在真 exe 上没生效）。
    // 真机复现：列表里一条空「新对话」+ 一条有消息的会话；点空会话（主区空态）再点有消息那条，
    // 空会话还在列表里，盘上 `<id>.meta.json` 的修改时间也没动。这一节走**真鼠标**：按下 + 松开
    // 两发打到列表视口上（切换会话只认 `QListWidget::itemClicked`），断言盘上和列表里都干净。
    {
        AgentSessionStore *store = controller->sessionStore();
        QListWidget *list = page->findChild<QListWidget *>(QStringLiteral("agentSessionList"));
        check(list != nullptr, "空会话：会话列表在");
        QPushButton *plus = page->findChild<QPushButton *>(QStringLiteral("agentNewSessionButton"));
        check(plus != nullptr, "空会话：「+」钮在");
        if (list != nullptr && plus != nullptr) {
            const auto clickSession = [&](const QString &id) {
                page->openSessionDrawer();
                QCoreApplication::processEvents();
                for (int i = 0; i < list->count(); ++i) {
                    QListWidgetItem *row = list->item(i);
                    if (row->data(Qt::UserRole).toString() != id) continue;
                    list->scrollToItem(row);
                    QCoreApplication::processEvents();
                    const QPoint local = list->visualItemRect(row).center();
                    const QPointF global(list->viewport()->mapToGlobal(local));
                    ::QMouseEvent press(QEvent::MouseButtonPress, QPointF(local), global,
                                        Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(list->viewport(), &press);
                    ::QMouseEvent release(QEvent::MouseButtonRelease, QPointF(local), global,
                                          Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                    QApplication::sendEvent(list->viewport(), &release);
                    QCoreApplication::processEvents();
                    return true;
                }
                return false;
            };
            const auto hasMeta = [&](const QString &id) {
                QList<AgentSessionMeta> metas;
                store->list(&metas, nullptr);
                for (const AgentSessionMeta &meta : metas) {
                    if (meta.id == id) return true;
                }
                return false;
            };
            const auto hasRow = [&](const QString &id) {
                for (int i = 0; i < list->count(); ++i) {
                    if (list->item(i)->data(Qt::UserRole).toString() == id) return true;
                }
                return false;
            };
            const auto makeSession = [&](const QString &title, const QString &line) {
                AgentSession made;
                QString makeProblem;
                if (!store->create(&made, &makeProblem)) return QString();
                Agent::Message mine;
                mine.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
                mine.role = Agent::Role::User;
                mine.content = line;
                mine.status = Agent::MessageStatus::Complete;
                mine.createdAt = QDateTime::currentDateTimeUtc();
                made.messages.append(mine);
                made.meta.title = title;
                if (!store->save(made, false, &makeProblem)) return QString();
                return made.meta.id;
            };

            const QString withMessages =
                makeSession(QStringLiteral("有消息的会话"), QStringLiteral("这条有消息，切走不该被丢"));
            check(!withMessages.isEmpty(), "空会话：造一条有消息的会话");

            // ① 「+」建一条空「新对话」并选中（产品的正常入口）。
            plus->click();
            QCoreApplication::processEvents();
            const QString blankId = controller->currentSessionId();
            check(!blankId.isEmpty() && blankId != withMessages, "空会话：「+」后停在新会话上", blankId);
            check(!blankId.isEmpty() && hasMeta(blankId) && !hasRow(blankId),
                  "空会话：空白「新对话」在盘上，但不占历史列表");

            // ② 点有消息的那条：空「新对话」应当当场丢掉。
            check(clickSession(withMessages), "空会话：点得到有消息那行");
            check(controller->currentSessionId() == withMessages, "空会话：切到了有消息的会话");
            check(!blankId.isEmpty() && !hasMeta(blankId), "空会话：空「新对话」从盘上没了", blankId);
            check(!blankId.isEmpty() && !hasRow(blankId), "空会话：空「新对话」从列表里没了");
            check(!QFileInfo::exists(AgentPaths::sessionMetaPath(blankId)),
                  "空会话：`<id>.meta.json` 不在了");

            // ③ 再建一条空「新对话」，这次先改个名：改过名的不算「没动过」。
            plus->click();
            QCoreApplication::processEvents();
            const QString renamedId = controller->currentSessionId();
            check(!renamedId.isEmpty() && renamedId != withMessages, "空会话：又停在新会话上", renamedId);
            QMetaObject::invokeMethod(page, "sessionRenameRequested", Qt::DirectConnection,
                                      Q_ARG(QString, renamedId),
                                      Q_ARG(QString, QStringLiteral("我改过名")));
            QCoreApplication::processEvents();
            AgentSession named;
            QString namedProblem;
            check(store->load(renamedId, &named, &namedProblem) &&
                      named.meta.title == QStringLiteral("我改过名"),
                  "空会话：改名落到了盘上", namedProblem);

            // ④ 从改过名的空会话切走：留着。
            check(clickSession(withMessages), "空会话：点回有消息那行");
            check(hasMeta(renamedId), "空会话：改过名的空会话不丢");
            check(hasRow(renamedId), "空会话：改过名的空会话还在列表里");

            // ⑤ 从有消息的会话切走：也留着。
            check(clickSession(renamedId), "空会话：点回改过名那行");
            check(controller->currentSessionId() == renamedId, "空会话：切到了改过名的会话");
            check(hasMeta(withMessages), "空会话：有消息的会话不丢");
            check(hasRow(withMessages), "空会话：有消息的会话还在列表里");

            // ⑥ 「+」不再攒第二条空「新对话」：当前会话有内容、盘上已有现成的空会话时切过去，不再新建
            //    （r104 的「列表里两条空会话」就是这个判断一次都没成立过）。
            AgentSession extra;
            QString extraProblem;
            check(store->create(&extra, &extraProblem), "空会话：盘上再摆一条空「新对话」", extraProblem);
            check(clickSession(withMessages), "空会话：点回有消息那行（好让「+」走找现成空会话那支）");
            plus->click();
            QCoreApplication::processEvents();
            check(controller->currentSessionId() == extra.meta.id,
                  "空会话：「+」复用盘上现成的空会话", controller->currentSessionId());

            // ⑦ #209 决定 1：旧会话里记着已删除的技能 id（mods）时读回 general，Auto-safe 照样能开。
            plus->click();
            QCoreApplication::processEvents();
            const QString legacyId = controller->currentSessionId();
            check(!legacyId.isEmpty() && !hasRow(legacyId),
                  "旧会话：空白「新对话」暂时不占历史列表", legacyId);
            QMetaObject::invokeMethod(page, "sessionRenameRequested", Qt::DirectConnection,
                                      Q_ARG(QString, legacyId),
                                      Q_ARG(QString, QStringLiteral("旧模式会话")));
            QCoreApplication::processEvents();
            check(hasRow(legacyId), "旧会话：改名后进入历史列表", legacyId);
            check(clickSession(withMessages), "旧会话：先切走，旧会话留在盘上");
            {
                AgentSession legacy;
                QString legacyProblem;
                check(store->load(legacyId, &legacy, &legacyProblem), "旧会话：读得到盘上那条",
                      legacyProblem);
                legacy.meta.skill = QStringLiteral("mods");  // 已经删掉的技能 id
                check(store->save(legacy, false, &legacyProblem), "旧会话：写回已删除的模式 id",
                      legacyProblem);
            }
            check(clickSession(legacyId), "旧会话：点回旧会话");
            check(controller->currentSessionId() == legacyId, "旧会话：切到了旧会话");
            check(controller->workflow()->skill().id == QStringLiteral("general"),
                  "旧会话：meta.skill=mods 读回成 general",
                  controller->workflow()->skill().id);
            check(controller->autoSafeEnabledForTest(),
                  "旧会话：切换旧会话后自动审批档下 Auto-safe 仍常开");
            controller->setPermissionMode(AgentPermissionMode::Ask);
            check(!controller->autoSafeEnabledForTest(), "旧会话：切到逐项确认档后关闭");
            controller->setPermissionMode(AgentPermissionMode::Auto);  // 还原默认自动审批档
        }
    }

    // #129：智能体恢复备份和「从快照恢复…」同三道闸 —— 实例正被占用时拒绝，盘上不动。
    {
        const QString instanceId = QStringLiteral("mw-backup-gate");
        const QString root = AppPaths::versionDir(instanceId);
        QDir().mkpath(root);
        const auto writeOptions = [&root](const QByteArray &bytes) {
            QFile file(root + QStringLiteral("/options.txt"));
            if (file.open(QIODevice::WriteOnly)) file.write(bytes);
        };
        const auto readOptions = [&root] {
            QFile file(root + QStringLiteral("/options.txt"));
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        writeOptions("fov:110\n");
        QString backupId;
        QString problem;
        check(AgentBackups::write(QString(AgentBackups::kTriggerCreate), instanceId,
                                  QStringLiteral("mw-session"), QString(), QStringLiteral("options"),
                                  {{QStringLiteral("options.txt"), QByteArray("fov:70\n")}},
                                  &backupId, nullptr, &problem),
              "备份闸：写一份智能体备份", problem);
        AgentLauncherHostImpl host(&window);
        QList<AgentHostBackupRef> refs;
        host.backups(&refs, nullptr);
        check(std::any_of(refs.cbegin(), refs.cend(), [&](const AgentHostBackupRef &ref) {
                  return ref.backupId == backupId && ref.instanceId == instanceId && ref.restorable;
              }),
              "备份闸：宿主列出新格式备份并带上实例");
        window.markFileOperationBusyForTest(instanceId);
        QString snapshot;
        const bool refused = !host.restoreBackup(QStringLiteral("mw-session"), backupId, &snapshot, &problem);
        window.releaseFileOperationBusyForTest(instanceId);
        check(refused && readOptions() == QByteArray("fov:110\n"),
              "★ 备份闸：实例正被占用时拒绝还原，文件不动", problem);
        problem.clear();
        check(host.restoreBackup(QStringLiteral("mw-session"), backupId, &snapshot, &problem) &&
                  readOptions() == QByteArray("fov:70\n") && !snapshot.isEmpty(),
              "备份闸：占用解除后还原成功并留下还原前备份", problem);
        check(!window.instanceBusyForTest(instanceId),
              "备份闸：恢复结束后实例不再记成忙");
        QDir(root).removeRecursively();
    }

    {
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        workspace.id = AgentWorkspaceStore::newId();
        workspace.sourceInstanceId = QStringLiteral("mw-interrupted-repair");
        workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
        workspace.rootPath = workspaces.workspaceRoot(workspace.id);
        workspace.status = QStringLiteral("ready");
        const QDir source(AppPaths::versionDir(workspace.sourceInstanceId));
        const QDir copy(workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId);
        const QString modified = QStringLiteral("config/changed.toml");
        const QString added = QStringLiteral("config/added.toml");
        const QByteArray original("value = 1\n");
        const QByteArray updated("value = 2\n");
        writeFileAt(source.filePath(modified), original);

        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        record.id = AgentRepairTransactionStore::newId();
        record.instanceId = workspace.sourceInstanceId;
        record.workspaceId = workspace.id;
        record.state = QStringLiteral("committing");
        record.scopes = {QStringLiteral("config")};
        QString problem;
        record.baseline = AgentRepairTransactionStore::captureBaseline(source.path(), record.scopes,
                                                                      &problem);
        check(problem.isEmpty() && record.baseline.contains(modified) &&
                  workspaces.create(workspace, &problem) && transactions.create(record, &problem),
              "#208 事务回滚：登记中断前的基线与工作区", problem);
        // 写出提交中途的现场。一个原文件已被替换，另一个文件已新增。
        const QDir backups(AgentPaths::transactionsDir() + QLatin1Char('/') + record.id +
                           QStringLiteral("/backups"));
        writeFileAt(backups.filePath(modified), original);
        writeFileAt(copy.filePath(modified), updated);
        writeFileAt(copy.filePath(added), updated);
        writeFileAt(source.filePath(modified), updated);
        writeFileAt(source.filePath(added), updated);

        QList<AgentRepairFinishResult> completions;
        AgentLauncherHostImpl host(&window);
        const bool started = host.finishTransaction(record.id, false,
            [&](const AgentRepairFinishResult &result) { completions.append(result); }, &problem);
        check(started && waitFor([&] { return !completions.isEmpty(); }) &&
                  completions.size() == 1 && completions.first().ok &&
                  !completions.first().committed && completions.first().transactionId == record.id &&
                  completions.first().changedFiles.contains(modified) &&
                  completions.first().changedFiles.contains(added),
              "#208 事务回滚：启动器宿主报告两份已回滚的文件", problem);
        QFile restored(source.filePath(modified));
        check(restored.open(QIODevice::ReadOnly) && restored.readAll() == original &&
                  !QFile::exists(source.filePath(added)) && QFile::exists(copy.filePath(added)) &&
                  transactions.load(record.id, &record, &problem) && !record.active() &&
                  workspaces.load(workspace.id, &workspace, &problem) &&
                  workspace.status == QStringLiteral("rolled_back"),
              "#208 事务回滚：恢复备份、移除新增文件并保留工作区", problem);

        // 旧启动器可能把未提交的工作区登记到了另一个游戏目录。
        AgentWorkspaceStore oldRoot(workspaces.recordsRoot(),
            AppPaths::launcherCacheDir() + QStringLiteral("/old-agent-workspaces"));
        AgentWorkspaceRecord misplaced = workspace;
        misplaced.id = AgentWorkspaceStore::newId();
        misplaced.versionId = AgentWorkspaceStore::newVersionId(misplaced.id);
        misplaced.rootPath = oldRoot.workspaceRoot(misplaced.id);
        AgentRepairTransactionRecord draft;
        draft.id = AgentRepairTransactionStore::newId();
        draft.instanceId = workspace.sourceInstanceId;
        draft.workspaceId = misplaced.id;
        draft.state = QStringLiteral("ready");
        draft.scopes = record.scopes;
        draft.baseline = record.baseline;
        check(oldRoot.create(misplaced, &problem) && transactions.create(draft, &problem)
                  && !workspaces.load(misplaced.id, nullptr, &problem),
              "旧工作区在别的游戏目录下，当前工具拒绝访问", problem);
        const QString lateFile = source.filePath(QStringLiteral("config/player-added.toml"));
        writeFileAt(lateFile, original);
        completions.clear();
        const bool discarded = host.finishTransaction(draft.id, false,
            [&](const AgentRepairFinishResult &result) { completions.append(result); }, &problem);
        check(discarded && waitFor([&] { return !completions.isEmpty(); }) && completions.first().ok
                  && completions.first().changedFiles.isEmpty() && QFile::exists(lateFile)
                  && transactions.load(draft.id, &draft, &problem) && !draft.active()
                  && QFileInfo::exists(misplaced.rootPath),
              "无提交或备份的旧草稿能结束，保留工作区和原实例文件", problem);
    }

    // 崩溃卡片「使用智能体询问」：另起一条会话、切崩溃急救、锁崩的那个实例、要求直接开工。
    {
        // 两张卡都是给人看的（崩溃卡片、开不开 Auto-safe 那一问）：这一节只量会话，不等鼠标。
        QCoreApplication::instance()->setProperty("wtfml.suppressCrashDialog", true);
        QCoreApplication::instance()->setProperty("wtfml.suppressAgentPrompt", true);
        const QString root = AppPaths::versionDir(QStringLiteral("mw-crash-forward"));
        QDir().mkpath(root + QStringLiteral("/mods"));
        AgentInstanceInfo info;
        info.id = QStringLiteral("mw-crash-forward");
        info.name = QStringLiteral("崩溃实例");
        info.gameRootId = AgentInstanceLocks::gameRootId(root);
        controller->setInstanceContextForTest(root, info);

        // 先备一条聊过两句的普通会话：转发必须另起一条，不往这条里续。
        fake.toolCallNext = false;
        fake.toolRounds = 0;
        emit page->newSessionRequested();
        controller->sendForTest(QStringLiteral("随便聊一句"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "崩溃转发：先备一条普通会话");
        const QString chatted = controller->currentSessionId();

        // 生产里崩溃卡片会带来 crashKey（判重与 crashKey 记账都靠它）。这里用报告型的键：
        // `exit@` 那种按秒生成，会和同一秒里任务中心那条撞上，判重后直接复用会话、不再发请求。
        const QString forwardKey =
            AgentCrashSnapshot::crashKey(info.id, QStringLiteral("crash-forward.txt"));
        const int startsBefore = fake.starts;
        controller->askAboutCrash(
            QStringLiteral("实例：崩溃实例\n退出码：0xC0000005（内存访问冲突）"), info.id, forwardKey);
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "崩溃转发：假模型答完");
        const QString forwarded = controller->currentSessionId();
        AgentSession crashSession;
        QString crashProblem;
        check(controller->sessionStore()->load(forwarded, &crashSession, &crashProblem),
              "崩溃转发：会话在盘上", crashProblem);
        check(crashSession.meta.skill == QStringLiteral("general"),
              "崩溃转发：会话元数据写的是唯一会话定义");
        check(!crashSession.messages.isEmpty() &&
                  crashSession.messages.constFirst().modelContext.contains(
                      QStringLiteral("Attached skill: crash-rescue")) &&
                  crashSession.messages.constFirst().modelContext.contains(
                      QStringLiteral("Attached skill: repair-plan")),
              "崩溃转发：首条用户消息附上 crash-rescue + repair-plan",
              crashSession.messages.isEmpty() ? QString()
                                              : crashSession.messages.constFirst().modelContext.left(80));
        check(crashSession.meta.instanceLock.id == info.id,
              "崩溃转发：锁住崩的那个实例", crashSession.meta.instanceLock.id);
        const QString asked =
            crashSession.messages.isEmpty() ? QString() : crashSession.messages.constFirst().content;
        check(asked.contains(QStringLiteral("直接开工")), "崩溃转发：提问要求直接开工、做完再汇报");
        check(asked.contains(QStringLiteral("0xC0000005")), "崩溃转发：崩溃摘要带进提问", asked.left(80));
        check(fake.lastRequest.systemPrompt.contains(QStringLiteral("## Skills")) &&
                  fake.lastRequest.systemPrompt.contains(QStringLiteral("WTFML Minecraft launcher")),
              "崩溃转发：系统提示是常驻 core + skill 索引");
        auto *crashStatus = page->findChild<QLabel *>(QStringLiteral("agentWorkflowStatus"));
        check(crashStatus != nullptr && crashStatus->text().startsWith(QStringLiteral("崩溃急救 · ")),
              "崩溃转发：状态行以「崩溃急救 · 」开头", crashStatus != nullptr ? crashStatus->text() : QString());
        check(page->findChild<QPushButton *>(QStringLiteral("agentPermissionButton")) != nullptr,
              "主界面：权限档下拉按钮可见");
        check(window.hudWindow() != nullptr &&
                  window.hudWindow()->findChild<QPushButton *>(QStringLiteral("agentAutoSafeButton")) == nullptr &&
                  window.hudWindow()->findChild<QPushButton *>(QStringLiteral("agentPermissionButton")) == nullptr,
              "HUD：既没有 Auto-safe 胶囊也没有权限档选择器");

        // 任务中心那一颗「询问智能体」走的是**同一条路**：先有一笔崩溃记录（带实例与退出码），
        // 再从任务详情那一条动作进来；会话/处置/实例的结果必须和上面一模一样。
        auto *crashController = window.findChild<CrashReportController *>();
        auto *detail = window.findChild<TaskDetailController *>();
        check(crashController != nullptr && detail != nullptr,
              "任务中心：崩溃记录与详情页控制器都已接线");
        if (crashController != nullptr && detail != nullptr) {
            CrashReportController::LaunchFacts facts;
            facts.instanceId = info.id;
            facts.instanceName = info.name;
            facts.requiredJavaMajor = 17;
            const Tasks::TaskId taskId = crashController->report(
                0, int(0xC0000005), true, facts, QStringLiteral("java.lang.RuntimeException: boom"),
                QStringLiteral("[main/ERROR]: java.lang.RuntimeException: boom"));
            TaskCenter::Item crashItem;
            check(window.taskCenterItemsForTest().isEmpty() ||
                      crashController->hasRecord(taskId),
                  "任务中心：异常退出那一条进了账本");
            const QString beforeAsk = controller->currentSessionId();
            const int startsBeforeAsk = fake.starts;
            // 这一颗现在先摆二级弹窗（使用已有对话或新建对话），那一发是嵌套事件循环：
            // 答案由定时器给 —— 先量弹窗上摆的是什么，再点「新建对话」。
            const auto drivePicker = [&](const std::function<void(InlineMessageBox *)> &act) {
                auto *timer = new QTimer(qApp);
                QObject::connect(timer, &QTimer::timeout, timer, [timer, act] {
                    InlineMessageBox *box = currentPrompt();
                    if (box == nullptr) return;
                    timer->stop();
                    timer->deleteLater();
                    act(box);
                });
                timer->start(10);
                detail->action(QString::number(taskId), TaskDetailPage::Action::AskAgent);
            };

            QString pickerText;
            int pickerRows = 0;
            bool pickerRowsOk = false;
            bool pickerButtonsOk = false;
            drivePicker([&](InlineMessageBox *box) {
                recordPrompt(box);
                pickerText = g_modalText;
                auto *list = box->findChild<QListWidget *>(AgentHandoffPicker::listName());
                auto *fresh = box->findChild<QPushButton *>(
                    AgentHandoffPicker::newConversationButtonName());
                QPushButton *cancel = box->buttonAt(0);
                if (list == nullptr || fresh == nullptr || cancel == nullptr) {
                    box->reject();  // 摆的不是那张二级弹窗：收掉，别把这一节卡在这儿
                    return;
                }
                pickerRows = list->count();
                pickerRowsOk = list->isVisible() && pickerRows > 0;
                for (int row = 0; row < list->count() && pickerRowsOk; ++row) {
                    auto *title = box->findChild<QLabel *>(AgentHandoffPicker::titleName(row));
                    auto *instance = box->findChild<QLabel *>(AgentHandoffPicker::instanceName(row));
                    // 每行：左边省略的对话标题、右边省略的绑定实例名（`elideMode` 是
                    // `ElidedLabel` 那个属性 —— 硬裁的 QLabel 上没有它）。
                    pickerRowsOk = title != nullptr && instance != nullptr &&
                                   (title->alignment() & Qt::AlignLeft) &&
                                   (instance->alignment() & Qt::AlignRight) &&
                                   title->property("elideMode").isValid() &&
                                   instance->property("elideMode").isValid();
                }
                const QPoint freshPos = fresh->mapTo(box, QPoint(0, 0));
                const QPoint cancelPos = cancel->mapTo(box, QPoint(0, 0));
                pickerButtonsOk = freshPos.x() < cancelPos.x() &&
                                  qAbs(freshPos.y() - cancelPos.y()) < 4;
                fresh->click();
            });
            check(pickerText == QStringLiteral("使用已有对话或新建对话"),
                  "任务中心：二级弹窗上面那句是「使用已有对话或新建对话」", pickerText);
            check(pickerRowsOk,
                  "任务中心：二级弹窗列出对话，每行左对齐标题、右对齐实例名（两格都会省略）",
                  QString::number(pickerRows));
            check(pickerButtonsOk, "任务中心：二级弹窗下面左「新建对话」右「取消」");
            // 这一颗是收页、排到下一轮才叫智能体的（见 `TaskDetailController::action`），
            // 所以先等“真的发出去了”，再等“答完” —— 不能只等后者，它上一轮就已经是完成态。
            check(waitFor([&] { return fake.starts == startsBeforeAsk + 1; }),
                  "任务中心：点「询问智能体」后自动发出一问");
            check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
                  "任务中心：假模型答完");
            const QString askedSession = controller->currentSessionId();
            check(fake.starts == startsBeforeAsk + 1 && askedSession != beforeAsk,
                  "任务中心：另起一条会话并发出一问", askedSession);
            AgentSession fromTask;
            QString fromTaskProblem;
            check(controller->sessionStore()->load(askedSession, &fromTask, &fromTaskProblem),
                  "任务中心：会话在盘上", fromTaskProblem);
            check(fromTask.meta.skill == QStringLiteral("general") &&
                      fromTask.meta.instanceLock.id == info.id,
                  "任务中心：同样锁住那个实例（系统提示不变）",
                  fromTask.meta.skill + QStringLiteral(" / ") + fromTask.meta.instanceLock.id);
            const QString taskPrompt =
                fromTask.messages.isEmpty() ? QString() : fromTask.messages.constFirst().content;
            check(taskPrompt.contains(QStringLiteral("直接开工")) &&
                      taskPrompt.contains(QStringLiteral("0xC0000005")),
                  "任务中心：提问同样要求直接开工并带上退出码", taskPrompt.left(80));

            // ---------- 再点一次：二级弹窗里挑**已有对话**那一行 ----------
            //
            // 崩溃要落进用户挑的那条对话（不再另起一条）；那条原本没绑实例 ⇒ 锁这次崩的那一个。
            const int startsBeforeRow = fake.starts;
            bool rowClicked = false;
            drivePicker([&](InlineMessageBox *box) {
                auto *list = box->findChild<QListWidget *>(AgentHandoffPicker::listName());
                if (list == nullptr) {
                    box->reject();
                    return;
                }
                for (int row = 0; row < list->count(); ++row) {
                    QListWidgetItem *item = list->item(row);
                    if (item->data(Qt::UserRole).toString() != chatted) continue;
                    // 走**真鼠标**：按下 + 松开两发打到列表视口上（这一行认的是
                    // `QListWidget::itemClicked`，行里那两格对鼠标透明）。
                    list->scrollToItem(item);
                    const QPoint local = list->visualItemRect(item).center();
                    const QPointF global(list->viewport()->mapToGlobal(local));
                    ::QMouseEvent press(QEvent::MouseButtonPress, QPointF(local), global,
                                        Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(list->viewport(), &press);
                    ::QMouseEvent release(QEvent::MouseButtonRelease, QPointF(local), global,
                                          Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                    QApplication::sendEvent(list->viewport(), &release);
                    rowClicked = true;
                    return;
                }
                box->reject();
            });
            check(rowClicked, "任务中心：二级弹窗里点到了已有对话那一行");
            check(waitFor([&] { return fake.starts == startsBeforeRow + 1; }),
                  "任务中心：挑已有对话后自动发出一问");
            check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
                  "任务中心：挑已有对话后假模型答完");
            check(controller->currentSessionId() == chatted,
                  "任务中心：崩溃落进用户挑的那条对话（没有另起一条）",
                  controller->currentSessionId());
            AgentSession picked;
            QString pickedProblem;
            const bool pickedLoaded = controller->sessionStore()->load(chatted, &picked, &pickedProblem);
            bool askedInPicked = false;
            for (const Agent::Message &message : picked.messages) {
                if (message.role == Agent::Role::User &&
                    message.content.contains(QStringLiteral("直接开工"))) {
                    askedInPicked = true;
                }
            }
            check(pickedLoaded && askedInPicked, "任务中心：那条对话里多了一条崩溃急救的提问",
                  pickedProblem);
            check(picked.meta.instanceLock.id == info.id,
                  "任务中心：那条对话原本没绑实例 ⇒ 锁这次崩的那一个",
                  picked.meta.instanceLock.id);

            // ---------- 第三次：「取消」回到上一级（详情页还在下面压着），什么都不发 ----------
            detail->open(QString::number(taskId));
            QCoreApplication::processEvents();
            check(currentPageOverlay() != nullptr, "任务中心：详情页摆出来了");
            const int startsBeforeCancel = fake.starts;
            const QString sessionBeforeCancel = controller->currentSessionId();
            drivePicker([](InlineMessageBox *box) {
                if (QPushButton *cancel = box->buttonAt(0)) cancel->click();
                else box->reject();
            });
            QCoreApplication::processEvents();
            check(currentPageOverlay() != nullptr, "任务中心：按「取消」后回到详情页");
            check(fake.starts == startsBeforeCancel &&
                      controller->currentSessionId() == sessionBeforeCancel,
                  "任务中心：按「取消」什么都不发、也不换对话");
            // 这一节把详情页留在覆盖层上：那一层会按住底下的智能体页（`retargetCoveredPage()`），
            // 后面的小节点不动它上面的按钮。收掉它，对话也切回这一节进来之前那一条。
            if (OverlayHost *host = currentPageOverlay()) host->evict();
            QCoreApplication::processEvents();
            controller->selectSessionForTest(beforeAsk);
            QCoreApplication::processEvents();

            const int beforeRejected = fake.starts;
            const auto priorChat = controller->currentSessionId();
            auto mismatch = info;
            mismatch.gameRootId = AgentInstanceLocks::gameRootId(root + QStringLiteral("-other"));
            controller->setInstanceContextForTest(root, mismatch);
            bool leaked = false;
            for (const auto &row : controller->handoffConversations(info.id))
                if (row.id == chatted || row.id == priorChat) leaked = true;
            check(!leaked && !controller->askAboutCrashInSession(chatted, QStringLiteral("other"), info.id),
                  "崩溃转发：同名异根对话不列出，过期选择也不能换锁");
            mismatch = info;
            mismatch.id = QStringLiteral("mw-crash-forward-other");
            controller->setInstanceContextForTest(root, mismatch);
            check(!controller->askAboutCrashInSession(chatted, QStringLiteral("wrong"), mismatch.id),
                  "崩溃转发：不能把崩溃交给同一目录里锁定其他实例的对话");
            mismatch = info;
            mismatch.exists = false;
            controller->setInstanceContextForTest(root, mismatch);
            check(!controller->askAboutCrashInSession({}, QStringLiteral("gone"), info.id)
                      && !controller->askAboutCrashInSession(chatted, QStringLiteral("gone"), info.id),
                  "崩溃转发：实例已删除，新建与已有对话都不能退回主页目标");
            controller->setInstanceContextForTest(root, info);
            check(!controller->askAboutCrashInSession(QStringLiteral("no-such-chat"), QStringLiteral("gone"), info.id)
                      && fake.starts == beforeRejected && controller->currentSessionId() == priorChat,
                  "崩溃转发：会话失效不切换、不发消息");
            fake.holdNext = true;
            controller->sendForTest(QStringLiteral("busy"));
            const bool running = waitFor([&] { return controller->loop()->busy(); });
            check(running && !controller->askAboutCrashInSession({}, QStringLiteral("busy"), info.id)
                      && !controller->askAboutCrashInSession(chatted, QStringLiteral("busy"), info.id)
                      && controller->currentSessionId() == priorChat && controller->loop()->busy(),
                  "崩溃转发：新建和已有对话都不能中止当前任务");
            controller->cancelForTest();
            fake.holdNext = false;
        }
        QDir(root).removeRecursively();
    }

    // 文件缺失提示「询问智能体」：另起一条会话、锁住缺文件的实例、首条消息带全量正文与两份手册。
    {
        QCoreApplication::instance()->setProperty("wtfml.suppressAgentPrompt", true);
        const QString instanceId = QStringLiteral("mw-missing-forward");
        const QString root = AppPaths::versionDir(instanceId);
        QDir().mkpath(root);
        AgentInstanceInfo info;
        info.id = instanceId;
        info.name = QStringLiteral("缺失实例");
        info.gameRootId = AgentInstanceLocks::gameRootId(root);
        controller->setInstanceContextForTest(root, info);

        // 先备一条聊过两句的普通会话：转发必须另起一条，不往这条里续。
        fake.toolCallNext = false;
        fake.toolRounds = 0;
        controller->sendForTest(QStringLiteral("随便聊一句"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "文件缺失转发：先备一条普通会话");
        const QString chatted = controller->currentSessionId();

        // 末尾这一行是「全量」的记号：界面那句提示只列前 8 / 前 10 条，转发之后它也得在。
        const QString context =
            QStringLiteral("实例：缺失实例（%1）\n97 个文件里 96 个要修：缺 96 个、坏 0 个\n"
                           "全量正文最后一行：lib95.jar — HTTP 403")
                .arg(instanceId);
        const int startsBefore = fake.starts;
        const bool asked = controller->askAboutMissingFiles(context, instanceId);
        check(asked && waitFor([&] { return fake.starts == startsBefore + 1; }),
              "文件缺失转发：入口发出这一问");
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "文件缺失转发：假模型答完");
        const QString forwarded = controller->currentSessionId();
        check(forwarded != chatted, "文件缺失转发：另起一条会话", forwarded);
        AgentSession missingSession;
        QString missingProblem;
        check(controller->sessionStore()->load(forwarded, &missingSession, &missingProblem),
              "文件缺失转发：会话在盘上", missingProblem);
        check(missingSession.meta.instanceLock.id == instanceId,
              "文件缺失转发：锁住出问题的实例", missingSession.meta.instanceLock.id);
        const QString missingPrompt = missingSession.messages.isEmpty()
                                          ? QString()
                                          : missingSession.messages.constFirst().content;
        check(missingPrompt.contains(QStringLiteral("直接开工")) &&
                  missingPrompt.contains(QStringLiteral("全量正文最后一行：lib95.jar — HTTP 403")),
              "文件缺失转发：首条消息要求直接开工并带上全量正文", missingPrompt.right(80));
        const QString missingContext = missingSession.messages.isEmpty()
                                           ? QString()
                                           : missingSession.messages.constFirst().modelContext;
        check(missingContext.contains(QStringLiteral("Attached skill: mod-maintenance")) &&
                  missingContext.contains(QStringLiteral("Attached skill: upgrade")) &&
                  missingContext.contains(QStringLiteral("Attached skill: repair-plan")),
              "文件缺失转发：首条用户消息附上 mod-maintenance + upgrade + repair-plan",
              missingContext.left(120));
        AgentRepairState::Store states;
        AgentRepairState::State state;
        check(states.load(forwarded, &state) &&
                  state.incidentReason == QStringLiteral("user_new_problem"),
              "文件缺失转发：处置起因记 user_new_problem", state.incidentReason);
        QDir(root).removeRecursively();
    }

    {
        const QString instanceId = QStringLiteral("mw-test-launch-restart");
        const QDir instance(AppPaths::versionDir(instanceId));
        instance.mkpath(QStringLiteral("."));
        writeFileAt(instance.filePath(instanceId + QStringLiteral(".json")),
                    QByteArrayLiteral("{\"id\":\"mw-test-launch-restart\",\"libraries\":[]}"));

        AgentWorkspaceStore store;
        const auto createEmptyWorkspace = [&] {
            AgentWorkspaceRecord record;
            record.id = AgentWorkspaceStore::newId();
            record.sourceInstanceId = instanceId;
            record.versionId = AgentWorkspaceStore::newVersionId(record.id);
            record.rootPath = store.workspaceRoot(record.id);
            QString problem;
            check(store.create(record, &problem), "#162 创建测试工作区", problem);
            return record.id;
        };
        const QString cancelledWorkspace = createEmptyWorkspace();
        const QString replacementWorkspace = createEmptyWorkspace();
        int cancelledCompletions = 0;
        QList<AgentTestLaunchSummary> replacementCompletions;
        AgentLauncherHostImpl host(&window);
        QString problem;
        check(host.startTestLaunch(instanceId, cancelledWorkspace, {},
                                   [&](const AgentTestLaunchSummary &) { ++cancelledCompletions; },
                                   &problem),
              "#162 启动第一轮工作区准备", problem);
        host.cancelTestLaunch();
        check(host.startTestLaunch(instanceId, replacementWorkspace, {},
                                   [&](const AgentTestLaunchSummary &summary) {
                                       replacementCompletions.append(summary);
                                   }, &problem),
              "#162 取消后立即启动下一轮工作区准备", problem);

        // 两个准备任务都结束后再处理信号，让旧回调与新回调确定会相遇。工作区缺实例时无需 Java。
        check(QThreadPool::globalInstance()->waitForDone(QDeadlineTimer(5000)),
              "#162 两轮工作区准备都已收尾");
        check(waitFor([&] { return !replacementCompletions.isEmpty(); }) &&
                  replacementCompletions.size() == 1 && cancelledCompletions == 0 &&
                  replacementCompletions.first().workspaceId == replacementWorkspace &&
                  !replacementCompletions.first().ok,
              "#162 仅新测试返回自己的准备结果");
        AgentWorkspaceRecord cancelled;
        check(store.load(cancelledWorkspace, &cancelled, &problem) &&
                  cancelled.status == QStringLiteral("cancelled"),
              "#162 旧工作区保留取消状态", problem);
    }

    {
        // 这一段比的是「工作流阶段变了也不改写请求前缀」：压缩会正当重写前缀（新的摘要与状态块），
        // 所以两轮之间不能跨压缩边界。这条会话里已经附过文件缺失转发的三份 skill 与崩溃手册，
        // 默认 32k 窗口下第二轮会先触发一次压缩 —— 这一段换成大窗口，压缩本身由后面 #211 那条钉。
        AgentProviderProfile roomy = profile;
        roomy.contextWindow = 1048576;
        controller->applyProfileForTest(roomy, secret);
        controller->beginCrashIncidentForTest(QStringLiteral("mw-163|crash.txt"));
        controller->sendForTest(QStringLiteral("检查崩溃原因"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "#163 崩溃急救首轮请求完成");
        const auto first = AgentProviderAdapters::buildRequest(
            profile, fake.lastRequest.messages, fake.lastRequest.systemPrompt, fake.lastRequest.tools);

        controller->workflow()->markFinished();
        controller->sendForTest(QStringLiteral("继续查看修复结果"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "#163 工作流阶段变化后第二轮请求完成");
        const auto second = AgentProviderAdapters::buildRequest(
            profile, fake.lastRequest.messages, fake.lastRequest.systemPrompt, fake.lastRequest.tools);
        const auto firstMessages = first.value(QStringLiteral("messages")).toArray();
        const auto secondMessages = second.value(QStringLiteral("messages")).toArray();
        const bool grew = secondMessages.size() > firstMessages.size();
        const bool prefixStable =
            std::equal(firstMessages.cbegin(), firstMessages.cend(), secondMessages.cbegin());
        const bool toolsStable =
            first.value(QStringLiteral("tools")) == second.value(QStringLiteral("tools"));
        // 失败时逐格报实测值：是哪一条消息被改写、还是工具定义变了，只看一句「不稳定」猜不出来。
        int firstDiff = -1;
        for (int i = 0; i < firstMessages.size() && i < secondMessages.size(); ++i) {
            if (firstMessages.at(i) == secondMessages.at(i)) continue;
            firstDiff = i;
            break;
        }
        QString stabilityDetail =
            QStringLiteral("first=%1 second=%2 prefix=%3 tools=%4 firstDiff=%5")
                .arg(firstMessages.size())
                .arg(secondMessages.size())
                .arg(prefixStable)
                .arg(toolsStable)
                .arg(firstDiff);
        if (firstDiff >= 0) {
            stabilityDetail += QStringLiteral("\nfirst[%1]=%2\nsecond[%1]=%3")
                                   .arg(firstDiff)
                                   .arg(QString::fromUtf8(QJsonDocument(firstMessages.at(firstDiff).toObject())
                                                              .toJson(QJsonDocument::Compact))
                                            .left(400),
                                        QString::fromUtf8(QJsonDocument(secondMessages.at(firstDiff).toObject())
                                                              .toJson(QJsonDocument::Compact))
                                            .left(400));
        }
        if (!toolsStable) {
            const QJsonArray firstTools = first.value(QStringLiteral("tools")).toArray();
            const QJsonArray secondTools = second.value(QStringLiteral("tools")).toArray();
            stabilityDetail += QStringLiteral("\ntools first=%1 second=%2")
                                   .arg(firstTools.size())
                                   .arg(secondTools.size());
            for (int i = 0; i < firstTools.size() && i < secondTools.size(); ++i) {
                if (firstTools.at(i) == secondTools.at(i)) continue;
                stabilityDetail += QStringLiteral("\ntool[%1] first=%2 second=%3")
                                       .arg(i)
                                       .arg(QString::fromUtf8(QJsonDocument(firstTools.at(i).toObject())
                                                                  .toJson(QJsonDocument::Compact))
                                                .left(240),
                                            QString::fromUtf8(QJsonDocument(secondTools.at(i).toObject())
                                                                  .toJson(QJsonDocument::Compact))
                                                .left(240));
                break;
            }
        }
        check(!firstMessages.isEmpty() && grew && prefixStable && toolsStable,
              "#163 工作流变化后，相邻请求的已有消息和工具定义保持稳定", stabilityDetail);
        const auto last = secondMessages.at(secondMessages.size() - 1).toObject()
                              .value(QStringLiteral("content")).toString();
        check(last.contains(QStringLiteral("\"stage\":\"report\"")),
              "#163 新消息携带本轮工作流阶段", last);
        controller->applyProfileForTest(profile, secret);
    }

    {
        // #317 E6：HUD 跟随智能体页当前会话，不再另起独立 HUD 会话；离页也不停正在跑的回合。
        //
        // 这一段会话里已经附上过文件缺失转发的三份 skill 与崩溃手册；默认 32k 窗口下第二条 HUD
        // 消息会先触发一次压缩，压缩投影会把被摘要掉的那段里的 `play` 正文捡回窗口的第一条消息，
        // 下面「play 只附一次」那条断言就测不到控制器自己的去重了。这一段换成大窗口；压缩本身
        // 由后面 #211 那条（端点回 ContextOverflow）钉。
        AgentProviderProfile roomy = profile;
        roomy.contextWindow = 1048576;
        controller->applyProfileForTest(roomy, secret);
        const QString previousSession = controller->currentSessionId();
        controller->sendFromHud(QStringLiteral("我想玩机械动力"));
        check(controller->workflow()->skill().id == QStringLiteral("general"),
              "HUD 提交后仍是唯一的会话定义", controller->workflow()->skill().id);
        check(!controller->currentSessionId().isEmpty() &&
                  controller->currentSessionId() == previousSession,
              "HUD 提交跟随智能体页当前会话，不另起新会话", controller->currentSessionId());
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "HUD 那一轮请求完成");
        check(fake.lastRequest.systemPrompt.contains(QStringLiteral("## Skills")),
              "HUD 请求带的是常驻提示词 + skill 索引");
        check(fake.lastRequest.messages.constLast().modelContext.contains(
                  QStringLiteral("Surface: HUD (small window). Keep replies to at most two short sentences.")),
              "HUD 消息带 Surface 一行（modelContext 随消息发出）");
        // #317 E3：play 手册随第一条 HUD 消息附上，之后就靠 `loadedSkills` 去重。
        // E6 之后 HUD 跟随智能体页当前会话，这条消息不一定是会话里的第一条，所以看**发出去的那一份**。
        check(fake.lastRequest.messages.constLast().modelContext.contains(
                  QStringLiteral("Attached skill: play")),
              "HUD 第一条消息附上 play 手册",
              fake.lastRequest.messages.constLast().modelContext.left(120));
        // 去掉 `play` 技能后 HUD 也有工作流，状态行照常显示（#317 E3）。
        AgentSession hudSession;
        QString hudProblem;
        check(controller->sessionStore()->load(controller->currentSessionId(), &hudSession,
                                               &hudProblem) &&
                  hudSession.meta.skill == QStringLiteral("general"),
              "HUD 会话在盘上记着唯一的会话定义", hudProblem);

        // #317 E6：离开智能体页不再打断正在跑的回合（无论是 HUD 还是完整界面发起的）。
        fake.holdNext = true;
        const int cancelledBefore = fake.cancelled.size();
        controller->sendFromHud(QStringLiteral("再来一句"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Requesting; }),
              "HUD 第二轮进入 Requesting");
        // 第二条 HUD 消息照旧带 Surface 一行，`play` 只在第一条附过一次（loadedSkills 去重）。
        check(fake.lastRequest.messages.constLast().modelContext.contains(
                  QStringLiteral("Surface: HUD (small window). Keep replies to at most two short sentences.")) &&
                  !fake.lastRequest.messages.constLast().modelContext.contains(
                      QStringLiteral("Attached skill: play")),
              "HUD 第二条消息带 Surface 一行、不再附 play",
              fake.lastRequest.messages.constLast().modelContext.left(120));
        controller->onPageHidden();
        check(controller->loop()->busy() && fake.cancelled.size() == cancelledBefore,
              "离开智能体页不停正在进行的回合", QString::number(fake.cancelled.size()));
        controller->cancelForTest();
        check(!controller->loop()->busy(), "显式停止可以取消进行中的回合");
        controller->applyProfileForTest(profile, secret);
    }

    // ---- 游戏内提问（#204）：一次游戏一条对话、锁运行中的实例、发不出去时回原因 ----
    {
        AgentProviderProfile roomy = profile;
        roomy.contextWindow = 1048576;
        controller->applyProfileForTest(roomy, secret);

        // 两个实例挂在清单里：游戏里跑的是第一个，锁的必须就是它（不是页面上当前那个）。
        const QString gameInstanceId = QStringLiteral("mw-game-running");
        const QString otherInstanceId = QStringLiteral("mw-game-other");
        const QString gameRoot = AppPaths::versionDir(gameInstanceId);
        QDir().mkpath(gameRoot);
        const QString rootId = AgentInstanceLocks::gameRootId(gameRoot);
        AgentInstanceInfo running;
        running.id = gameInstanceId;
        running.name = QStringLiteral("游戏里那个");
        running.exists = true;
        running.gameRootId = rootId;
        AgentInstanceInfo other;
        other.id = otherInstanceId;
        other.name = QStringLiteral("别的实例");
        other.exists = true;
        other.gameRootId = rootId;
        // 前面的用例用 setInstanceContextForTest() 钉了单个实例（那份夹具不看清单），这里
        // 换回「主页当前实例 + 实例清单」那两路，锁的才是清单里运行中的那一个。
        controller->setInstanceContextProvider([running] { return running; });
        controller->setInstanceListProvider([running, other] {
            return QList<AgentInstanceInfo>{running, other};
        });

        const QString decoySession = controller->currentSessionId();
        const QJsonObject context{
            {QStringLiteral("minecraft"), QStringLiteral("26.2")},
            {QStringLiteral("loader"), QStringLiteral("fabric")},
            {QStringLiteral("dimension"), QStringLiteral("minecraft:overworld")},
            {QStringLiteral("heldItem"),
             QJsonObject{{QStringLiteral("id"), QStringLiteral("minecraft:stone")},
                         {QStringLiteral("name"), QStringLiteral("石头")}}}};

        // 第一次提问：新起一条对话、锁到运行中的实例。
        const QString firstKey = GameBridge::sessionKey(11);
        const int startsBeforeAsk = fake.starts;
        const QString firstReason =
            controller->sendFromGame(firstKey, gameInstanceId, QStringLiteral("信标怎么做"), context);
        check(firstReason.isEmpty(), "游戏内提问：配好接口时返回空串（发出去了）", firstReason);
        check(waitFor([&] { return fake.starts == startsBeforeAsk + 1; }) &&
                  waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "游戏内提问：这一问发给模型并答完");
        const QString gameSession = controller->currentSessionId();
        check(!gameSession.isEmpty(), "游戏内提问：有了一条对话");
        AgentSession askOne;
        QString askProblem;
        check(controller->sessionStore()->load(gameSession, &askOne, &askProblem),
              "游戏内提问：对话在盘上", askProblem);
        check(askOne.meta.instanceLock.id == gameInstanceId,
              "游戏内提问：锁的是运行中的那个实例（不是清单里别的实例）",
              askOne.meta.instanceLock.id);
        const QString firstModelContext =
            askOne.messages.isEmpty() ? QString() : askOne.messages.constFirst().modelContext;
        check(firstModelContext.contains(QStringLiteral("In-game context reported by the game")) &&
                  firstModelContext.contains(QStringLiteral("dimension=minecraft:overworld")) &&
                  firstModelContext.contains(QStringLiteral("Attached skill: in-game")),
              "游戏内提问：现场行与 in-game 手册进了 modelContext", firstModelContext.left(160));

        // 同一次游戏的第二问：还是这条对话。
        const int startsBeforeSecond = fake.starts;
        check(controller->sendFromGame(firstKey, gameInstanceId, QStringLiteral("还要什么材料"), context)
                  .isEmpty(),
              "游戏内提问：同一次游戏的第二问也发得出去");
        check(waitFor([&] { return fake.starts == startsBeforeSecond + 1; }) &&
                  waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "游戏内提问：第二问答完");
        check(controller->currentSessionId() == gameSession,
              "游戏内提问：两次提问落在同一条对话", controller->currentSessionId());

        // 玩家在启动器里切去别的对话：回到游戏那条再发。
        check(!decoySession.isEmpty() && decoySession != gameSession,
              "游戏内提问：先备一条别的对话", decoySession);
        controller->selectSessionForTest(decoySession);
        check(controller->currentSessionId() == decoySession, "游戏内提问：切去了别的对话");
        const int startsBeforeReturn = fake.starts;
        check(controller->sendFromGame(firstKey, gameInstanceId, QStringLiteral("接着说"), context)
                  .isEmpty(),
              "游戏内提问：切走之后也发得出去");
        check(waitFor([&] { return fake.starts == startsBeforeReturn + 1; }) &&
                  waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "游戏内提问：切回来那一问答完");
        check(controller->currentSessionId() == gameSession,
              "游戏内提问：玩家切走后，提问回到游戏那条对话", controller->currentSessionId());

        // 换一次游戏：另起一条对话。
        const QString secondKey = GameBridge::sessionKey(12);
        const int startsBeforeNewGame = fake.starts;
        check(controller->sendFromGame(secondKey, gameInstanceId, QStringLiteral("换了把游戏"), context)
                  .isEmpty(),
              "游戏内提问：换一次游戏后的提问发得出去");
        check(waitFor([&] { return fake.starts == startsBeforeNewGame + 1; }) &&
                  waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "游戏内提问：新游戏的问答完");
        const QString secondGameSession = controller->currentSessionId();
        check(secondGameSession != gameSession && secondGameSession != decoySession,
              "游戏内提问：换一次游戏另起一条对话", secondGameSession);

        // 游戏结束忘掉对应关系：对话本身留着，下一次同一会话号再问会另起一条。
        controller->forgetGameSession(secondKey);
        AgentSession kept;
        QString keptProblem;
        check(controller->sessionStore()->load(secondGameSession, &kept, &keptProblem),
              "游戏内提问：游戏结束后原来的对话留着", keptProblem);
        const int startsBeforeAgain = fake.starts;
        check(controller->sendFromGame(secondKey, gameInstanceId, QStringLiteral("又开了一把"), context)
                  .isEmpty(),
              "游戏内提问：游戏结束后再问发得出去");
        check(waitFor([&] { return fake.starts == startsBeforeAgain + 1; }) &&
                  waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "游戏内提问：游戏结束后的那一问答完");
        check(controller->currentSessionId() != secondGameSession,
              "游戏内提问：忘掉对应关系之后再问另起一条对话", controller->currentSessionId());

        // ---- B2 / B4：换对话时发信号（主窗口据此记进会话账）；游戏里另起对话不再出提示 ----
        {
            const QString mapKey = GameBridge::sessionKey(21);
            QList<QPair<QString, QString>> mapped;
            QStringList notices;
            const QMetaObject::Connection mapConn = QObject::connect(
                controller, &AgentController::gameSessionMapped, controller,
                [&mapped](const QString &key, const QString &conversationId) {
                    mapped.append({key, conversationId});
                });
            const QMetaObject::Connection noticeConn = QObject::connect(
                controller, &AgentController::hudNotice, controller,
                [&notices](const QString &text) { notices.append(text); });

            // 这一局第一次提问：新起一条对话，映射信号带上新 id。
            const int startsBeforeMap = fake.starts;
            check(controller->sendFromGame(mapKey, gameInstanceId, QStringLiteral("B2 第一问"), context)
                      .isEmpty(),
                  "B2：这一局的第一问发得出去");
            check(waitFor([&] { return fake.starts == startsBeforeMap + 1; }) &&
                      waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
                  "B2：第一问答完");
            const QString firstMapped = controller->currentSessionId();
            check(mapped.size() == 1 && mapped.constFirst().first == mapKey &&
                      mapped.constFirst().second == firstMapped && !firstMapped.isEmpty() &&
                      controller->gameConversationForTest(mapKey) == firstMapped,
                  "★ B2：映射建立时发一次信号（会话键 + 对话 id）",
                  mapped.isEmpty() ? QString() : mapped.constFirst().first + QLatin1Char('/') +
                                                         mapped.constFirst().second);
            check(!notices.contains(QCoreApplication::translate("AgentController", "已新建会话。")),
                  "★ B4：游戏里起对话不再发「已新建会话。」", notices.join(QLatin1Char('|')));

            // 同一局再问：映射没换，不再发信号。
            const int startsBeforeSame = fake.starts;
            check(controller->sendFromGame(mapKey, gameInstanceId, QStringLiteral("B2 第二问"), context)
                      .isEmpty(),
                  "B2：同一局的第二问发得出去");
            check(waitFor([&] { return fake.starts == startsBeforeSame + 1; }) &&
                      waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
                  "B2：第二问答完");
            check(mapped.size() == 1 && controller->gameConversationForTest(mapKey) == firstMapped,
                  "B2：同一局里映射没换就不发信号", QString::number(mapped.size()));

            // 那一局那条对话没了（不可用）：另起一条，映射换一次，信号再发一次 —— 会话账跟着换。
            check(controller->deleteSessionForTest(firstMapped), "B2 前提：把这一局用的对话删掉");
            const int startsBeforeRemap = fake.starts;
            check(controller->sendFromGame(mapKey, gameInstanceId, QStringLiteral("B2 第三问"), context)
                      .isEmpty(),
                  "B2：对话没了之后的提问发得出去");
            check(waitFor([&] { return fake.starts == startsBeforeRemap + 1; }) &&
                      waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
                  "B2：第三问答完");
            const QString remapped = controller->currentSessionId();
            check(remapped != firstMapped && mapped.size() == 2 &&
                      mapped.constLast().first == mapKey && mapped.constLast().second == remapped &&
                      controller->gameConversationForTest(mapKey) == remapped,
                  "★ B2：映射换过一次就再发一次信号（新的对话 id）",
                  QString::number(mapped.size()) + QLatin1Char('/') + remapped);
            check(!notices.contains(QCoreApplication::translate("AgentController", "已新建会话。")),
                  "★ B4：对话不可用另起一条时也不发「已新建会话。」",
                  notices.join(QLatin1Char('|')));

            // 接回来的一局把账上的 id 装回来：**不发信号**（那 id 本来就是账上读出来的，
            // 发出去只是让主窗口把同一个值原样再写一遍盘）；装过之后提问落在同一条对话里。
            const QString restoredKey = GameBridge::sessionKey(22);
            controller->rememberGameSession(restoredKey, remapped);
            check(mapped.size() == 2 && controller->gameConversationForTest(restoredKey) == remapped,
                  "★ B2：rememberGameSession() 装回接回来那一局的对话，且不再发信号",
                  QString::number(mapped.size()));
            const int startsBeforeRestored = fake.starts;
            check(controller->sendFromGame(restoredKey, gameInstanceId, QStringLiteral("B2 接回来问一句"),
                                           context)
                      .isEmpty(),
                  "B2：接回来的那一局发得出去");
            check(waitFor([&] { return fake.starts == startsBeforeRestored + 1; }) &&
                      waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
                  "B2：接回来的那一问答完");
            check(controller->currentSessionId() == remapped && mapped.size() == 2,
                  "★ B2：接回来的那一局接着用账上那条对话（不再另起、也不再发信号）",
                  controller->currentSessionId());
            controller->forgetGameSession(restoredKey);
            controller->forgetGameSession(mapKey);
            QObject::disconnect(mapConn);
            QObject::disconnect(noticeConn);
        }

        // 智能体正忙：返回原因，不发送。
        fake.holdNext = true;
        controller->sendForTest(QStringLiteral("先占住这一轮"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Requesting; }),
              "游戏内提问：先让智能体正忙");
        const int startsWhileBusy = fake.starts;
        const QString busySession = controller->currentSessionId();
        const QString busyReason = controller->sendFromGame(
            GameBridge::sessionKey(13), gameInstanceId, QStringLiteral("忙时问一句"), context);
        check(busyReason == QStringLiteral("智能体正忙，请稍候再试。"),
              "游戏内提问：正忙时返回「智能体正忙，请稍候再试。」", busyReason);
        check(fake.starts == startsWhileBusy && controller->currentSessionId() == busySession,
              "游戏内提问：正忙时一个请求都不发、也不切会话");
        controller->cancelForTest();
        check(!controller->loop()->busy(), "游戏内提问：占位那一轮停得下来");

        // 没配模型接口：返回原因（与 configurationProblem() 同一句话），不发送。
        controller->applyProfileForTest(AgentProviderProfile{}, QString());
        const int startsWithoutApi = fake.starts;
        const QString apiReason = controller->sendFromGame(
            GameBridge::sessionKey(14), gameInstanceId, QStringLiteral("没配接口时问一句"), context);
        check(!apiReason.isEmpty() && apiReason == controller->configurationProblem() &&
                  !apiReason.contains(QStringLiteral("正忙")),
              "游戏内提问：没配接口时返回配置问题的原因", apiReason);
        check(fake.starts == startsWithoutApi, "游戏内提问：没配接口时一个请求都不发");
        controller->applyProfileForTest(profile, secret);

        QDir(gameRoot).removeRecursively();
    }

    // 实例目录故意不存在，地区限制应先于实例检查返回，避免进入工作区复制与启动流程。
    {
        const RegionScope region(u"US");
        const QString restriction = AccountStore::offlineRestriction();
        const QString missingInstance = QUuid::createUuid().toString(QUuid::WithoutBraces);
        QString launchProblem;
        bool completed = false;
        AgentTestLaunchRunner runner(&window);
        const bool started = runner.start(missingInstance, {}, {},
                                          [&](const AgentTestLaunchSummary &) { completed = true; }, &launchProblem);
        check(!restriction.isEmpty() && !started && !completed && launchProblem == restriction,
              "未验证微软账号时，隔离离线试启动在检查实例前同步拒绝", launchProblem);
    }

    // ---- #446 返工②：启动失败的原因只认「这次启动」建出来的任务 ----
    //
    // 造法：先给这个实例留一条上次启动失败的任务，再让它这一次启动不建任务
    // （实例写进 versions/ 之后不刷新主页那份清单 ⇒ `launchInstance()` 找不着它、直接早退）。
    // 期望是兜底句，不是那条旧任务的原因。
    {
        auto *activity = window.findChild<ActivityCenterController *>();
        Tasks::TaskManager *tasks = activity != nullptr ? activity->tasks() : nullptr;
        check(tasks != nullptr, "HUD 启动：任务账本找得到");
        const QString instanceId = QStringLiteral("mw-hud-launch-stale");
        const QString offlineName = QStringLiteral("hud_offline");
        QString accountProblem;
        const bool offline = AccountStore::addOffline(offlineName, &accountProblem);
        check(offline || AccountStore::isOffline(AccountStore::activeUuid()),
              "HUD 启动：离线身份就位（跳过登录卡那一条）", accountProblem);
        if (tasks != nullptr) {
            // 一份落成的加载器型实例：json 只要 id + inheritsFrom，`wtfml.meta` 在场才算装完
            // （否则 `isUnfinishedImport()` 会把这份薄 json 认成没导完的导入，别从列表里看见）。
            writeFileAt(AppPaths::versionJsonPath(instanceId),
                        QByteArrayLiteral("{\"id\":\"mw-hud-launch-stale\",\"inheritsFrom\":\"1.20.1\"}"));
            writeFileAt(AppPaths::versionMetaPath(instanceId), QByteArrayLiteral("{}"));
            const Tasks::TaskId stale =
                activity->begin(Tasks::TaskKind::Launch,
                                QStringLiteral("启动 上一次那个"), instanceId);
            activity->finish(
                stale, false,
                QStringLiteral("上一次的失败原因（不该被这一次拿去用）"), false);
            QThread::msleep(20);  // 让两条时间戳分得开（毫秒精度）

            AgentPlayHostImpl host(&window);
            bool answered = false;
            bool started = true;
            QString reason = QStringLiteral("kept");
            QString problem;
            const bool began = host.launch(
                instanceId,
                [&](bool ok, const QString &failReason) {
                    started = ok;
                    reason = failReason;
                    answered = true;
                },
                &problem);
            check(began, "HUD 启动：launch 开得起来", problem);
            check(pumpUntil([&] { return answered; }, 8000), "HUD 启动：这一次的结果回来了");
            check(!started && reason == QStringLiteral("启动没有完成，原因见任务中心。"),
                  "★ HUD 启动：这一次没建任务时回兜底句，不拿旧任务的原因",
                  reason);
            QDir(AppPaths::versionDir(instanceId)).removeRecursively();
        }
        if (offline) AccountStore::remove(AccountStore::offlineUuidFor(offlineName));
    }

    // #215：加密会话的会话日志里不留原文 —— 用户消息、标题（取自首条消息）、工具参数。
    // 未加密会话保持原样（诊断要看原文），这一节只查加密这一侧。
    {
        const QString root = QDir::tempPath() + QStringLiteral("/wtfml-agent-mw-encrypted-") +
                             QUuid::createUuid().toString(QUuid::WithoutBraces);
        QDir().mkpath(root + QStringLiteral("/config"));
        QFile config(root + QStringLiteral("/config/a.toml"));
        check(config.open(QIODevice::WriteOnly), "#215 加密会话：造一个实例配置文件", config.fileName());
        config.write("maxMemory = 4096\n");
        config.close();
        AgentInstanceInfo info;
        info.id = QStringLiteral("mw-encrypted-1");
        info.name = QStringLiteral("加密会话实例");
        info.gameRootId = AgentInstanceLocks::gameRootId(root);
        controller->setInstanceContextForTest(root, info);

        emit page->newSessionRequested();
        QCoreApplication::processEvents();
        const QString sessionId = controller->currentSessionId();
        emit page->encryptToggled(true);  // 等价于界面上勾「本会话加密」
        AgentSession encryptedSession;
        QString encryptProblem;
        check(!sessionId.isEmpty() &&
                  controller->sessionStore()->load(sessionId, &encryptedSession, &encryptProblem) &&
                  encryptedSession.meta.encrypted,
              "#215 加密会话：会话已切到加密存储", encryptProblem);

        const QString plain = QStringLiteral("加密会话里的这条原文不该进日志");
        // 这一节验的是审批流：切到逐项确认档（默认的自动审批档下实例内脱敏只读不再弹卡）。
        controller->setPermissionMode(AgentPermissionMode::Ask);
        fake.toolCallNext = true;
        fake.toolRounds = 0;
        controller->sendForTest(plain);
        const bool paused =
            waitFor([&] { return controller->loop()->state() == AgentLoop::State::AwaitingApproval; });
        check(paused, "#215 加密会话：工具调用停下来等审批",
              QString::number(static_cast<int>(controller->loop()->state())));
        controller->approveToolForTest(true);
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "#215 加密会话：审批之后这一轮跑完");

        // 再切回这条会话：日志里 `session open … title=` 那一行这时才写。
        emit page->sessionSelected(sessionId);
        QCoreApplication::processEvents();

        AgentSession settled;
        controller->sessionStore()->load(sessionId, &settled, nullptr);
        const QString logPath =
            AgentPaths::logsDir() + QLatin1Char('/') + sessionId + QStringLiteral(".log");
        QFile logFile(logPath);
        check(logFile.open(QIODevice::ReadOnly), "#215 加密会话：会话日志文件在", logPath);
        const QString log = QString::fromUtf8(logFile.readAll());
        logFile.close();
        check(log.contains(QStringLiteral("textHash=")), "#215 加密会话：用户消息只落指纹",
              log.left(160));
        check(!settled.meta.title.isEmpty() && log.contains(QStringLiteral("titleHash=")) &&
                  !log.contains(settled.meta.title.left(6)),
              "#215 加密会话：标题只落指纹", settled.meta.title);
        check(log.contains(QStringLiteral("argsHash=")) && !log.contains(QStringLiteral("config/a.toml")),
              "#215 加密会话：工具参数只落指纹", log.left(160));
        check(!log.contains(plain), "#215 加密会话：日志里没有用户消息原文");

        fake.toolCallNext = false;
        fake.toolRounds = 0;
        QDir(root).removeRecursively();
        controller->setPermissionMode(AgentPermissionMode::Auto);
    }

    // #211-1 控制器端到端：触发压缩（写入本地 System 说明）后本轮聊天失败，点重试能重新发出并完成。
    {
        emit page->newSessionRequested();
        QCoreApplication::processEvents();
        controller->sendForTest(QStringLiteral("准备压缩前的第一轮"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "#211 重试回归：先完成第一轮，供第二轮触发上下文超长压缩");
        // 首发返回 ContextOverflow -> Loop 自动发 compaction（控制器插入本地 System 说明）->
        // 压缩后的正式请求失败（不可自动重试的 400）-> 形成 [User, System, Assistant(Error)]。
        fake.nextChatErrors = {
            Agent::Error{Agent::ErrorKind::ContextOverflow,
                         QStringLiteral("This model's maximum context length is 8192 tokens."),
                         400, -1, false},
            Agent::Error{Agent::ErrorKind::Protocol, QStringLiteral("临时协议失败"),
                         400, -1, false},
        };
        controller->sendForTest(QStringLiteral("触发压缩后失败的一轮"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Failed; }),
              "#211 重试回归：压缩后正式请求失败进入 Failed");
        AgentSession failedSession;
        QString loadProblem;
        check(controller->sessionStore()->load(controller->currentSessionId(), &failedSession,
                                               &loadProblem),
              "#211 重试回归：加载失败后的会话", loadProblem);
        const qsizetype count = failedSession.messages.size();
        const QString failedId =
            count > 0 ? failedSession.messages.constLast().id : QString();
        check(count >= 3 && failedSession.messages.at(count - 2).role == Agent::Role::System &&
                  failedSession.messages.at(count - 1).role == Agent::Role::Assistant &&
                  failedSession.messages.at(count - 1).status == Agent::MessageStatus::Error,
              "#211 重试回归：压缩说明（System）排在失败助手消息之前");
        const int startsBeforeRetry = fake.starts;
        emit page->retryRequested(failedId);
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }) &&
                  fake.starts == startsBeforeRetry + 1,
              "#211 重试回归：压缩后本轮失败，点重试能重新发出并完成");
    }

    // #209 B2-4：所有「新的一次处置」只走一个入口（`startIncident()` / `resumeIncident()`）。
    // 盘上的 `incident.reason` 是那一次处置的收据；内存这边看计划与 Auto-safe 有没有残留。
    {
        // repair.begin 按 `AppPaths::versionDir(id)` 找实例目录，所以实例造在测试数据根下面。
        AgentInstanceInfo home;
        home.id = QStringLiteral("mw-b24-home");
        home.name = QStringLiteral("B2-4 主页实例");
        home.gameRootId = AgentInstanceLocks::gameRootId(QDir::tempPath());
        AgentInstanceInfo other;
        other.id = QStringLiteral("mw-b24-other");
        other.name = QStringLiteral("B2-4 另一个实例");
        other.gameRootId = home.gameRootId;
        QDir().mkpath(AppPaths::versionDir(home.id) + QStringLiteral("/mods"));
        QDir().mkpath(AppPaths::versionDir(other.id));
        QFile modFile(AppPaths::versionDir(home.id) + QStringLiteral("/mods/a.jar"));
        if (modFile.open(QIODevice::WriteOnly)) {
            modFile.write("jar");
            modFile.close();
        }
        // 两个实例要一起出现：`instances()` 只在没走测试实例时才问清单提供者。
        controller->setInstanceListProvider([home, other] {
            return QList<AgentInstanceInfo>{home, other};
        });
        controller->setInstanceContextProvider([home] { return home; });
        AgentRepairState::Store states;

        {
            controller->setStrictEgressForTest(true);
            emit page->newSessionRequested();
            emit page->instanceChosen(QStringLiteral("client:") + home.id);
            const QString draft = QStringLiteral("仅发送这句");
            page->composer()->setPlainText(draft);
            {
                PromptAnswerer cancel({1});
                cancel.start();
                emit page->instanceSummaryRequested();
                check(cancel.answered.size() == 1 && cancel.answered.first().text.contains("minecraft=") &&
                          cancel.answered.first().text.contains("mods=") && page->composer()->toPlainText() == draft,
                      "#521 严格模式预览字段和值，取消保留原稿");
            }
            {
                auto sameId = home;
                sameId.gameRootId = AgentInstanceLocks::gameRootId(QDir::tempPath() + QStringLiteral("/Other"));
                controller->setInstanceListProvider([sameId] { return QList<AgentInstanceInfo>{sameId}; });
                PromptAnswerer guard({1});
                guard.start();
                emit page->instanceSummaryRequested();
                check(guard.answered.isEmpty() && page->composer()->toPlainText() == draft,
                      "实例锁：切换游戏根后不能预览同名实例的概况");
                controller->setInstanceListProvider([home, other] { return QList<AgentInstanceInfo>{home, other}; });
            }
            controller->sendForTest(page->composer()->toPlainText());
            check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }) &&
                      !fake.lastRequest.messages.isEmpty() && fake.lastRequest.messages.constLast().content == draft &&
                      !fake.lastRequest.messages.constLast().modelContext.contains("Locked instance:"),
                  "#521 严格模式取消预览后仍能发送，未自动加入实例概况");
            {
                PromptAnswerer accept({0});
                accept.start();
                emit page->instanceSummaryRequested();
                check(accept.answered.size() == 1 && !accept.answered.first().text.isEmpty() &&
                          page->composer()->toPlainText().contains(accept.answered.first().text),
                      "#521 仅将用户预览过的字段放进可编辑草稿");
            }
            page->composer()->clear();
            controller->setStrictEgressForTest(false);
            emit page->newSessionRequested();
            emit page->instanceChosen(QStringLiteral("client:") + home.id);
            controller->sendForTest(draft);
            check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }) &&
                      !fake.lastRequest.messages.isEmpty() &&
                      fake.lastRequest.messages.constLast().modelContext.contains("Locked instance:"),
                  "#521 对照：同一实例在标准模式的首轮包含概况");
        }


        const auto approvePlan = [&](const QString &goal) {
            AgentPlanStep open;
            open.tool = QStringLiteral("repair.begin");
            open.arguments = QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
            open.reason = QStringLiteral("开一个事务");
            AgentPlanStep verify;
            verify.tool = QStringLiteral("diagnostics.crashSnapshot");
            verify.reason = QStringLiteral("看一眼崩溃现场");
            verify.verify = true;  // 计划必须带一条验证步，不然提交就被拒
            QString planProblem;
            const bool submitted = controller->workflow()->submitPlan(
                goal, QList<AgentPlanStep>{open, verify}, &planProblem);
            check(submitted, "B2-4 夹具：计划提交得上去", planProblem);
            controller->workflow()->approvePlan(true);
            check(controller->workflow()->planApproved(), "B2-4 夹具：计划已批准");
        };
        const auto statusText = [&](const QJsonObject &status) {
            return QString::fromUtf8(QJsonDocument(status).toJson(QJsonDocument::Compact));
        };

        // (1) 新建会话：计划已批准时点「+」→ 工作流回到 collect，盘上记 new_session（P1）。
        // 当前会话先要有内容，否则「+」只是继续用这条空的、根本不会新建。
        controller->sendForTest(QStringLiteral("先看崩溃日志"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "B2-4：当前会话先有内容，「+」才会真的新建");
        // 「+」优先复用盘上的空「新对话」：清掉别的空会话，这一下才一定新建。
        QList<AgentSessionMeta> metas;
        controller->sessionStore()->list(&metas, nullptr);
        for (const AgentSessionMeta &meta : metas) {
            if (meta.id != controller->currentSessionId() && meta.messageCount == 0) {
                controller->deleteSessionForTest(meta.id);
            }
        }
        approvePlan(QStringLiteral("修好启动崩溃"));
        emit page->newSessionRequested();
        QCoreApplication::processEvents();
        const QString startedSession = controller->currentSessionId();
        const QJsonObject afterNew = controller->workflowStatusForTest();
        check(afterNew.value(QStringLiteral("stage")).toString() == QStringLiteral("collect") &&
                  afterNew.value(QStringLiteral("steps")).toInt() == 0 &&
                  !afterNew.value(QStringLiteral("planApproved")).toBool(),
              "B2-4 P1：新建会话不带旧计划，工作流回到 collect", statusText(afterNew));
        AgentRepairState::State newState;
        check(states.load(startedSession, &newState) &&
                  newState.incidentReason == QStringLiteral("new_session"),
              "B2-4 P1：新会话的 state.json 记着 new_session", newState.incidentReason);

        // (2) 崩溃转发：盘上记 new_crash 起因、附 crash-rescue 技能（P5 / C1-3）。
        QCoreApplication::instance()->setProperty("wtfml.suppressAgentPrompt", true);
        const QString heapKey =
            AgentCrashSnapshot::crashKey(home.id, QStringLiteral("heap.txt"),
                                         QDateTime::currentDateTimeUtc());
        const bool forwarded =
            controller->askAboutCrash(QStringLiteral("java.lang.OutOfMemoryError: Java heap space"),
                                      home.id, heapKey);
        QCoreApplication::instance()->setProperty("wtfml.suppressAgentPrompt", false);
        check(forwarded, "B2-4：崩溃转发开得起来");
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "B2-4：崩溃转发这一轮跑完");
        AgentRepairState::State crashState;
        check(states.load(controller->currentSessionId(), &crashState) &&
                  crashState.incidentReason == QStringLiteral("new_crash") &&
                  crashState.skill == QStringLiteral("general") && !crashState.crashKey.isEmpty(),
              "C1-3：崩溃转发写的是 new_crash 起因、crashKey 与唯一会话定义",
              crashState.incidentReason + QLatin1Char('/') + crashState.skill);

        {
            const auto clientSession = controller->currentSessionId();
            AgentInstanceInfo server = home;
            server.server = true;
            server.gameRootId = AgentInstanceLocks::gameRootId(AppPaths::minecraftDir());
            server.lastStartedAt = QDateTime::currentMSecsSinceEpoch();
            controller->setServerListProvider([server] { return QList<AgentInstanceInfo>{server}; });
            emit page->instanceChipRequested();
            auto *picker = page->findChild<QWidget *>(QStringLiteral("agentInstanceMenu"));
            auto *first = picker ? picker->findChild<QPushButton *>(QStringLiteral("agentInstanceOption0")) : nullptr;
            check(first && first->accessibleName().contains(QStringLiteral("服务端")),
                  "最近启动的服务端排在客户端前面");
            if (picker) picker->close();
            QCoreApplication::processEvents();
            const int before = fake.starts;
            const QString key = QStringLiteral("same-name-server-crash");
            const bool asked = controller->askAboutCrash(QStringLiteral("Server console fixture"), server.id,
                                                         key, server.gameRootId);
            check(asked && waitFor([&] { return fake.starts > before; }) &&
                      fake.lastRequest.messages.constLast().content.contains(QStringLiteral("Server console fixture")),
                  "服务端崩溃沿用客户端发送路径，并带入控制台摘要");
            controller->cancelForTest();
            const auto serverSession = controller->currentSessionId();
            AgentSession storedServer;
            check(serverSession != clientSession && controller->sessionStore()->load(serverSession, &storedServer, nullptr) &&
                      storedServer.meta.instanceLock.server && storedServer.meta.instanceLock.id == home.id,
                  "同名客户端与服务端分别锁定，服务端目标随会话保存");
            const int beforeRepeat = fake.starts;
            controller->askAboutCrash(QStringLiteral("Server console fixture"), server.id, key, server.gameRootId);
            check(controller->currentSessionId() == serverSession && fake.starts == beforeRepeat,
                  "重复询问同一次服务端崩溃复用会话");
            controller->selectSessionForTest(clientSession);
            controller->setServerListProvider({});
        }

        // (3) 计划已批准时选「在本会话切换」：计划作废、记 user_new_problem（P2 / C1-3）。
        approvePlan(QStringLiteral("换实例前再批一次计划"));
        answerNextPrompt(1);  // 「在本会话切换」（{新建会话, 在本会话切换, 取消}）
        controller->chooseInstanceForTest(other.id);
        QCoreApplication::processEvents();
        const QJsonObject afterSwitch = controller->workflowStatusForTest();
        check(afterSwitch.value(QStringLiteral("stage")).toString() == QStringLiteral("collect") &&
                  afterSwitch.value(QStringLiteral("steps")).toInt() == 0 &&
                  !afterSwitch.value(QStringLiteral("planApproved")).toBool(),
              "B2-4 P2：「在本会话切换」之后旧计划作废", statusText(afterSwitch));
        AgentRepairState::State switchState;
        check(states.load(controller->currentSessionId(), &switchState) &&
                  switchState.incidentReason ==
                      QStringLiteral("user_new_problem") &&
                  switchState.instanceId == other.id,
              "C1-3：切换实例写的是 user_new_problem 起因",
              switchState.incidentReason + QLatin1Char('/') + switchState.instanceId);

        // (4) 先 repair.begin 再开 Auto-safe：授权器当场就有那个事务，不等下一次工具调用（P4）。
        approvePlan(QStringLiteral("先开事务再开 Auto-safe"));
        Agent::ToolCall begin;
        begin.id = QStringLiteral("mw-b24-begin");
        begin.name = QStringLiteral("repair.begin");
        begin.arguments = QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
        fake.script = {begin};
        controller->sendForTest(QStringLiteral("开一个事务"));
        // 决定 2：计划批准覆盖计划内的当前这一步（工具名与整份参数都对得上），不再弹卡。
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }, 15000),
              "B2-4：计划覆盖 repair.begin，直接复制完工作区、这一轮跑完");
        AgentRepairState::State began;
        check(states.load(controller->currentSessionId(), &began) &&
                  began.transactionId.startsWith(QStringLiteral("tx-")),
              "B2-4：事务 id 落进了任务状态", began.transactionId);
        check(controller->autoSafeEnabledForTest(),
              "B2-4：自动审批档下 Auto-safe 常开");
        const QPair<QString, QString> bound = controller->autoSafeTransactionForTest();
        check(bound.first == began.transactionId && !bound.second.isEmpty(),
              "B2-4：repair.begin 后授权器已绑定该事务",
              bound.first + QLatin1Char('/') + bound.second);
        check(!page->noticeText().contains(QStringLiteral("已绑定事务")),
              "智能体页：repair.begin 之后不出现事务绑定提示", page->noticeText());
        auto *railStatus = page->findChild<QLabel *>(QStringLiteral("agentWorkflowStatus"));
        // #317 E3 / C1-2：前缀看 crashKey，不看会话定义。换实例 = 新处置、crashKey 清空 → 不带前缀；
        // 同一会话里再来一次带 crashKey 的处置 → 立刻带上前缀。
        check(railStatus != nullptr &&
                  !railStatus->text().startsWith(QStringLiteral("崩溃急救 · ")),
              "C1-2：没有 crashKey 的会话，状态行不带急救前缀",
              railStatus != nullptr ? railStatus->text() : QString());
        controller->beginCrashIncidentForTest(QStringLiteral("mw-c12|crash.txt"));
        QCoreApplication::processEvents();
        check(railStatus != nullptr &&
                  railStatus->text().startsWith(QStringLiteral("崩溃急救 · ")),
              "C1-2：有 crashKey 的会话，状态行带「崩溃急救 · 」前缀",
              railStatus != nullptr ? railStatus->text() : QString());
        // 换回一次不带 crashKey 的新处置，后面的用例照旧从「有活动事务」接着写。
        controller->beginCrashIncidentForTest(QString());
        QCoreApplication::processEvents();

        // #317 E4：会话内换实例不关闭 Auto-safe，而是按当前权限档重绑到新实例并清空旧事务绑定。
        answerNextPrompt(1);  // 「在本会话切换」
        controller->chooseInstanceForTest(home.id);
        QCoreApplication::processEvents();
        check(controller->autoSafeEnabledForTest() &&
                  controller->autoSafeTransactionForTest().first.isEmpty(),
              "#317 E4：会话内换实例保持 Auto-safe 开启并清空旧事务绑定");

        // 收尾：删掉两个实例目录。
        QDir(AppPaths::versionDir(home.id)).removeRecursively();
        QDir(AppPaths::versionDir(other.id)).removeRecursively();
    }

    // #317 E3 修：切会话 = 新处置。计划、阶段与碰过的工具不能带进另一条会话；待附的 skill
    // 也只属于上一条会话。
    {
        QCoreApplication::instance()->setProperty("wtfml.suppressCrashDialog", true);
        QCoreApplication::instance()->setProperty("wtfml.suppressAgentPrompt", true);
        const QString instId = QStringLiteral("mw-e3-switch");
        const QString instDir = AppPaths::versionDir(instId);
        QDir().mkpath(instDir + QStringLiteral("/crash-reports"));
        QDir().mkpath(instDir + QStringLiteral("/mods"));
        {
            QFile jar(instDir + QStringLiteral("/mods/sample.jar"));
            if (jar.open(QIODevice::WriteOnly)) {
                jar.write("jar");
                jar.close();
            }
            QFile report(instDir + QStringLiteral("/crash-reports/crash-switch.txt"));
            if (report.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                report.write("---- Minecraft Crash Report ----\n"
                             "Description: Initializing game\n"
                             "java.lang.OutOfMemoryError: Java heap space\n");
                report.close();
            }
        }
        AgentInstanceInfo inst;
        inst.id = instId;
        inst.name = QStringLiteral("E3 切换测试实例");
        inst.gameRootId = AgentInstanceLocks::gameRootId(QDir::tempPath());
        controller->setInstanceListProvider([inst] { return QList<AgentInstanceInfo>{inst}; });
        controller->setInstanceContextProvider([inst] { return inst; });
        fake.toolCallNext = false;
        fake.toolRounds = 0;
        fake.script.clear();

        // 「+」优先复用盘上的空「新对话」：清掉别的空会话，这一下才一定新建。
        const auto dropBlankSessions = [&] {
            QList<AgentSessionMeta> metas;
            controller->sessionStore()->list(&metas, nullptr);
            for (const AgentSessionMeta &meta : metas) {
                if (meta.id != controller->currentSessionId() && meta.messageCount == 0) {
                    controller->deleteSessionForTest(meta.id);
                }
            }
        };

        const QString keyA =
            AgentCrashSnapshot::crashKey(instId, QStringLiteral("crash-switch.txt"));
        check(controller->askAboutCrash(QStringLiteral("E3 修：崩溃 A"), instId, keyA),
              "切会话：A 会话由崩溃卡片建立");
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "切会话：A 会话第一轮跑完");
        const QString sessionA = controller->currentSessionId();

        // A：批准一份计划，再调一次 crashSnapshot（碰过的工具记进工作流）。
        AgentPlanStep planBegin;
        planBegin.tool = QStringLiteral("repair.begin");
        planBegin.arguments =
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
        planBegin.reason = QStringLiteral("开一个事务");
        AgentPlanStep planVerify;
        planVerify.tool = QStringLiteral("logs.tail");
        planVerify.arguments = QJsonObject{{QStringLiteral("lines"), 20}};
        planVerify.reason = QStringLiteral("看日志");
        planVerify.verify = true;
        QString planProblem;
        const bool planned = controller->workflow()->submitPlan(
            QStringLiteral("E3 修：A 的计划"), {planBegin, planVerify}, &planProblem);
        controller->workflow()->approvePlan(true);
        check(planned && controller->workflow()->planApproved(),
              "切会话：A 会话已批准一份计划", planProblem);
        Agent::ToolCall snap;
        snap.id = QStringLiteral("mw-e3-switch-snap");
        snap.name = QStringLiteral("diagnostics.crashSnapshot");
        snap.arguments =
            QJsonObject{{QStringLiteral("reportId"), QStringLiteral("crash-switch.txt")}};
        fake.script = {snap};
        controller->sendForTest(QStringLiteral("A 会话看一眼崩溃快照"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "切会话：A 会话调过 crashSnapshot");
        const QJsonObject stateA = controller->workflowStatusForTest();
        check(stateA.value(QStringLiteral("steps")).toInt() == 2 &&
                  stateA.value(QStringLiteral("planApproved")).toBool(),
              "切会话：A 会话带着已批准的计划",
              QString::fromUtf8(QJsonDocument(stateA).toJson(QJsonDocument::Compact)));

        // B 会话：另起一条并且先有内容，免得切走时被当成空「新对话」丢掉。
        dropBlankSessions();
        emit page->newSessionRequested();
        QCoreApplication::processEvents();
        const QString sessionB = controller->currentSessionId();
        controller->sendForTest(QStringLiteral("B 会话先聊一句"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "切会话：B 会话跑完一轮");
        check(!sessionB.isEmpty() && sessionB != sessionA, "切会话：B 是另一条会话", sessionB);

        // 切回 A：盘上的 crashKey 续上；计划与碰过的工具不跨会话。
        controller->selectSessionForTest(sessionA);
        QCoreApplication::processEvents();
        QString gateProblem;
        const bool aCanFinish = controller->workflow()->canFinish(&gateProblem);
        check(controller->repairStateForTest().crashKey == keyA && !aCanFinish &&
                  gateProblem.contains(QStringLiteral("diagnostics.crash")),
              "切回 A：crashKey 从盘上续上，碰过的工具没带回来（完成闸重新要求拿现场）",
              gateProblem);

        // 切到 B：A 的计划、阶段与碰过的工具都不在，崩溃完成闸也不会因为 A 而放行。
        controller->selectSessionForTest(sessionB);
        QCoreApplication::processEvents();
        const QJsonObject stateB = controller->workflowStatusForTest();
        const bool bCanFinish = controller->workflow()->canFinish(&gateProblem);
        check(controller->repairStateForTest().crashKey.isEmpty() &&
                  stateB.value(QStringLiteral("stage")).toString() == QStringLiteral("collect") &&
                  stateB.value(QStringLiteral("steps")).toInt() == 0 &&
                  !stateB.value(QStringLiteral("planApproved")).toBool() && !bCanFinish &&
                  !gateProblem.contains(QStringLiteral("现场")),
              "切到 B：不带 A 的计划、阶段与碰过的工具",
              QString::fromUtf8(QJsonDocument(stateB).toJson(QJsonDocument::Compact)) +
                  QLatin1Char('/') + gateProblem);

        // 回合结束排下的待附 skill 只对当时那条会话的下一条消息有效：换一条会话再发，不带 crash-rescue。
        dropBlankSessions();
        emit page->newSessionRequested();
        QCoreApplication::processEvents();
        const QString sessionC = controller->currentSessionId();
        controller->sendForTest(QStringLiteral("C 会话先聊一句"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "切会话：C 会话跑完一轮");
        check(!sessionC.isEmpty() && sessionC != sessionA && sessionC != sessionB,
              "切会话：C 是第三条会话", sessionC);
        controller->beginCrashIncidentForTest(QStringLiteral("mw-e3-switch|crash-pending.txt"));
        QCoreApplication::processEvents();
        controller->selectSessionForTest(sessionB);
        QCoreApplication::processEvents();
        controller->sendForTest(QStringLiteral("B 会话接着说一句"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "切会话：B 会话这一轮跑完");
        check(!fake.lastRequest.messages.constLast().modelContext.contains(
                  QStringLiteral("Attached skill: crash-rescue")),
              "切会话：B 的第一条消息不带 C 排下的 crash-rescue",
              fake.lastRequest.messages.constLast().modelContext.left(120));

        // 切回 C：盘上有 crashKey、手册还没加载过 → 续接的这条消息附上（旧崩溃会话续接）。
        controller->selectSessionForTest(sessionC);
        QCoreApplication::processEvents();
        controller->sendForTest(QStringLiteral("C 会话接着修"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "切会话：C 会话续接这一轮跑完");
        check(fake.lastRequest.messages.constLast().modelContext.contains(
                  QStringLiteral("Attached skill: crash-rescue")),
              "切回 C：旧崩溃会话续接时附上 crash-rescue",
              fake.lastRequest.messages.constLast().modelContext.left(120));

        // 点「+」也一样：新会话的处置是新开的，第一条消息不带 crash-rescue。
        controller->beginCrashIncidentForTest(QStringLiteral("mw-e3-switch|crash-plus.txt"));
        QCoreApplication::processEvents();
        dropBlankSessions();
        emit page->newSessionRequested();
        QCoreApplication::processEvents();
        check(controller->currentSessionId() != sessionC &&
                  controller->currentSessionId() != sessionA,
              "切会话：「+」建了另一条会话", controller->currentSessionId());
        controller->sendForTest(QStringLiteral("新会话第一句"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "切会话：「+」出来的新会话第一轮跑完");
        check(!fake.lastRequest.messages.constLast().modelContext.contains(
                  QStringLiteral("Attached skill: crash-rescue")),
              "「+」的新会话第一条消息不带 C 排下的 crash-rescue",
              fake.lastRequest.messages.constLast().modelContext.left(120));

        QCoreApplication::instance()->setProperty("wtfml.suppressAgentPrompt", false);
        QDir(instDir).removeRecursively();
    }

    // #209 B2-4 + #317 E4：没有会话时在自动审批档下 Auto-safe 已开启（sessionId 为空），
    // 发第一条消息补建会话后保持开启并认领新会话。
    {
        AgentRepairState::Store states;
        QList<AgentSessionMeta> metas;
        controller->sessionStore()->list(&metas, nullptr);
        for (const AgentSessionMeta &meta : metas) controller->deleteSessionForTest(meta.id);
        QCoreApplication::processEvents();
        check(controller->currentSessionId().isEmpty(), "B2-4：先清到一条会话都没有",
              controller->currentSessionId());

        check(controller->autoSafeEnabledForTest(),
              "B2-4：没有会话时自动审批档下 Auto-safe 已开启");
        check(controller->autoSafeSessionForTest().isEmpty(),
              "C2-2 收养：没有会话时授权 sessionId 为空",
              controller->autoSafeSessionForTest());

        controller->sendForTest(QStringLiteral("第一条消息：先看崩溃日志"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "B2-4：补建会话这一轮跑完");
        check(controller->autoSafeEnabledForTest(),
              "★ B2-4：补建会话不关掉 Auto-safe");
        // C2-2 收养：补建会话之后授权绑到新会话上，否则复核会让它第一发工具调用就失效。
        check(controller->autoSafeSessionForTest() == controller->currentSessionId() &&
                  !controller->autoSafeSessionForTest().isEmpty(),
              "★ C2-2 收养：补建会话后 Auto-safe 绑的是新会话",
              controller->autoSafeSessionForTest() + QLatin1Char('/') +
                  controller->currentSessionId());
        AgentRepairState::State state;
        check(states.load(controller->currentSessionId(), &state) &&
                  state.incidentReason == QStringLiteral("new_session"),
              "B2-4：补建出来的会话仍记 new_session 起因", state.incidentReason);

        // #317 E4：完全访问档自动批准计划并发出 autoExecuted 信号。
        QList<AgentApprovalPolicy::AutoExecutedRecord> autoRecords;
        const QMetaObject::Connection autoConn = QObject::connect(
            controller, &AgentController::autoExecuted, controller,
            [&autoRecords](const AgentApprovalPolicy::AutoExecutedRecord &rec) {
                autoRecords.append(rec);
            });
        controller->setPermissionMode(AgentPermissionMode::Full);
        check(controller->permissionMode() == AgentPermissionMode::Full &&
                  AgentSettings::permissionMode() == AgentPermissionMode::Full &&
                  controller->autoSafeEnabledForTest(),
              "#317 E4：切到完全访问档并持久化、Auto-safe 保持开启");
        Agent::ToolCall fullPlan;
        fullPlan.id = QStringLiteral("mw-e4-full-plan");
        fullPlan.name = QStringLiteral("workflow.submitPlan");
        fullPlan.arguments = QJsonObject{
            {QStringLiteral("goal"), QStringLiteral("验证完全访问自动审批计划")},
            {QStringLiteral("steps"),
             QJsonArray{QJsonObject{{QStringLiteral("tool"), QStringLiteral("settings.set")},
                                    {QStringLiteral("arguments"),
                                     QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                                                 {QStringLiteral("value"), QStringLiteral("4096")}}},
                                    {QStringLiteral("reason"), QStringLiteral("调内存")}},
                        QJsonObject{{QStringLiteral("tool"), QStringLiteral("logs.tail")},
                                    {QStringLiteral("arguments"), QJsonObject{}},
                                    {QStringLiteral("reason"), QStringLiteral("核对")},
                                    {QStringLiteral("verify"), true}}}}};
        const AgentToolResult fullPlanRes = controller->compositeEngine()->invoke(fullPlan);
        check(fullPlanRes.status == AgentToolResult::Status::Ok &&
                  controller->workflow()->planApproved() && autoRecords.size() == 1 &&
                  autoRecords.constFirst().toolName == QStringLiteral("workflow.submitPlan"),
              "#317 E4：完全访问档自动批准计划并触发 autoExecuted 信号", fullPlanRes.summary);
        QCoreApplication::processEvents();
        const auto findAutoCard = [page](const QString &recordId) -> AgentAutoExecutedCard * {
            for (AgentAutoExecutedCard *card : page->findChildren<AgentAutoExecutedCard *>()) {
                if (card->cardId() == recordId) return card;
            }
            return nullptr;
        };
        {
            AgentAutoExecutedCard *planCard = findAutoCard(QStringLiteral("mw-e4-full-plan"));
            auto *planUndoBtn = planCard != nullptr
                                    ? planCard->findChild<QPushButton *>(
                                          QStringLiteral("agentAutoExecutedUndoButton"))
                                    : nullptr;
            check(planCard != nullptr && (planUndoBtn == nullptr || planUndoBtn->isHidden()),
                  "#317 E5：autoExecuted 画出「已自动执行」卡，无需还原的计划卡不显示按钮");
        }

        // #317 E5：四种 UndoKind 的还原路径、失败提示与会话重载持久化。
        {
            const QString e5SessionId = controller->currentSessionId();

            // 1) BackupRestore：创建真实备份，篡改文件后点「还原」恢复原状；无效 backupId 报失败。
            const QString backupInst = QStringLiteral("mw-e5-backup-inst");
            const QString backupInstDir = AppPaths::versionDir(backupInst);
            QDir().mkpath(backupInstDir);
            const auto writeText = [](const QString &path, const QByteArray &bytes) {
                QFile f(path);
                if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(bytes);
            };
            const auto readText = [](const QString &path) -> QByteArray {
                QFile f(path);
                return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
            };
            const QString optPath = backupInstDir + QStringLiteral("/options.txt");
            writeText(optPath, "fov:90\n");
            QString backupId;
            QString backupProblem;
            check(AgentBackups::write(QString(AgentBackups::kTriggerCreate), backupInst, e5SessionId,
                                      QString(), QStringLiteral("options"),
                                      {{QStringLiteral("options.txt"), QByteArray("fov:90\n")}},
                                      &backupId, nullptr, &backupProblem),
                  "#317 E5：创建 BackupRestore 演示备份", backupProblem);
            writeText(optPath, "fov:120\n");

            AgentApprovalPolicy::AutoExecutedRecord recBackup;
            recBackup.id = QStringLiteral("e5-undo-backup");
            recBackup.sessionId = e5SessionId;
            recBackup.instanceId = backupInst;
            recBackup.toolName = QStringLiteral("resources.install");
            recBackup.displayName = QStringLiteral("安装资源");
            recBackup.summary = QStringLiteral("已自动安装模组并生成写前备份。");
            recBackup.undoKind = AgentApprovalPolicy::UndoKind::BackupRestore;
            recBackup.undoHandle = QJsonObject{{QStringLiteral("backupId"), backupId}};
            controller->recordAutoExecutedForTest(recBackup);
            QCoreApplication::processEvents();
            AgentAutoExecutedCard *backupCard = findAutoCard(recBackup.id);
            auto *backupBtn = backupCard != nullptr
                                  ? backupCard->findChild<QPushButton *>(
                                        QStringLiteral("agentAutoExecutedUndoButton"))
                                  : nullptr;
            check(backupBtn != nullptr && backupBtn->isEnabled() &&
                      backupBtn->text() == QStringLiteral("还原"),
                  "#317 E5：BackupRestore 卡按钮文案为「还原」");
            if (backupBtn != nullptr) backupBtn->click();
            QCoreApplication::processEvents();
            check(readText(optPath) == "fov:90\n" && backupBtn != nullptr &&
                      !backupBtn->isEnabled() && backupBtn->text() == QStringLiteral("已还原"),
                  "#317 E5：BackupRestore 还原文件并将按钮置为禁用「已还原」");

            // 1b) BackupRestore 失败路径：不存在的 backupId 在卡片上显示失败原因且按钮保持可点。
            AgentApprovalPolicy::AutoExecutedRecord recBackupFail = recBackup;
            recBackupFail.id = QStringLiteral("e5-undo-backup-fail");
            recBackupFail.undoHandle = QJsonObject{{QStringLiteral("backupId"), QStringLiteral("missing-backup-id")}};
            controller->recordAutoExecutedForTest(recBackupFail);
            QCoreApplication::processEvents();
            AgentAutoExecutedCard *failCard = findAutoCard(recBackupFail.id);
            auto *failBtn = failCard != nullptr
                                ? failCard->findChild<QPushButton *>(
                                      QStringLiteral("agentAutoExecutedUndoButton"))
                                : nullptr;
            if (failBtn != nullptr) failBtn->click();
            QCoreApplication::processEvents();
            auto *failErr = failCard != nullptr
                                ? failCard->findChild<QLabel *>(
                                      QStringLiteral("agentAutoExecutedError"))
                                : nullptr;
            check(failBtn != nullptr && failBtn->isEnabled() && failErr != nullptr &&
                      !failErr->isHidden() && !failErr->text().isEmpty(),
                  "#317 E5：还原失败在卡上显示原因且按钮不置为已还原");

            // 2) LoaderRollback：准备真实加载器快照，改写版本 JSON 后点「还原」恢复原字节。
            const QString loaderInst = QStringLiteral("mw-e5-loader-inst");
            const QString loaderJsonPath = AppPaths::versionJsonPath(loaderInst);
            QDir().mkpath(AppPaths::versionDir(loaderInst));
            const QByteArray oldLoaderJson = "{\"id\":\"mw-e5-loader-inst\",\"inheritsFrom\":\"old-loader\"}\n";
            writeText(loaderJsonPath, oldLoaderJson);
            AgentLoaderTransaction::Record txRec;
            QString txProblem;
            check(AgentLoaderTransaction::prepare(
                      loaderInst,
                      QStringLiteral("versions/") + loaderInst + QLatin1Char('/') + loaderInst +
                          QStringLiteral(".json"),
                      oldLoaderJson, true, QStringLiteral("old-loader"),
                      QStringLiteral("new-loader"), &txRec, &txProblem),
                  "#317 E5：准备 LoaderRollback 真实快照", txProblem);
            writeText(loaderJsonPath, "{\"id\":\"mw-e5-loader-inst\",\"inheritsFrom\":\"new-loader\"}\n");

            AgentApprovalPolicy::AutoExecutedRecord recLoader;
            recLoader.id = QStringLiteral("e5-undo-loader");
            recLoader.sessionId = e5SessionId;
            recLoader.instanceId = loaderInst;
            recLoader.toolName = QStringLiteral("loader.attach");
            recLoader.displayName = QStringLiteral("切换加载器");
            recLoader.summary = QStringLiteral("已切换至 new-loader。");
            recLoader.undoKind = AgentApprovalPolicy::UndoKind::LoaderRollback;
            recLoader.undoHandle = QJsonObject{{QStringLiteral("recordId"), txRec.id}};
            controller->recordAutoExecutedForTest(recLoader);
            QCoreApplication::processEvents();
            AgentAutoExecutedCard *loaderCard = findAutoCard(recLoader.id);
            auto *loaderBtn = loaderCard != nullptr
                                  ? loaderCard->findChild<QPushButton *>(
                                        QStringLiteral("agentAutoExecutedUndoButton"))
                                  : nullptr;
            check(loaderBtn != nullptr && loaderBtn->text() == QStringLiteral("还原"),
                  "#317 E5：LoaderRollback 卡按钮文案为「还原」");
            if (loaderBtn != nullptr) loaderBtn->click();
            QCoreApplication::processEvents();
            check(readText(loaderJsonPath) == oldLoaderJson && loaderBtn != nullptr &&
                      !loaderBtn->isEnabled() && loaderBtn->text() == QStringLiteral("已还原"),
                  "#317 E5：LoaderRollback 恢复版本 JSON 并置按钮为「已还原」");

            // 3) DiscardLoaderDir：构造派生加载器目录，点「撤销安装」调用 discardHalfInstalled 清理。
            const QString targetLoaderId = QStringLiteral("fabric-loader-e5-discard");
            const QString targetLoaderDir = AppPaths::versionDir(targetLoaderId);
            QDir().mkpath(targetLoaderDir);
            writeText(AppPaths::versionJsonPath(targetLoaderId),
                      "{\"id\":\"fabric-loader-e5-discard\",\"inheritsFrom\":\"1.20.4\"}\n");
            AgentApprovalPolicy::AutoExecutedRecord recDiscard;
            recDiscard.id = QStringLiteral("e5-undo-discard");
            recDiscard.sessionId = e5SessionId;
            recDiscard.toolName = QStringLiteral("loader.install");
            recDiscard.displayName = QStringLiteral("安装加载器");
            recDiscard.summary = QStringLiteral("已安装加载器 fabric-loader-e5-discard。");
            recDiscard.undoKind = AgentApprovalPolicy::UndoKind::DiscardLoaderDir;
            recDiscard.undoHandle = QJsonObject{{QStringLiteral("targetVersionId"), targetLoaderId}};
            controller->recordAutoExecutedForTest(recDiscard);
            QCoreApplication::processEvents();
            AgentAutoExecutedCard *discardCard = findAutoCard(recDiscard.id);
            auto *discardBtn = discardCard != nullptr
                                   ? discardCard->findChild<QPushButton *>(
                                         QStringLiteral("agentAutoExecutedUndoButton"))
                                   : nullptr;
            check(discardBtn != nullptr && discardBtn->text() == QStringLiteral("撤销安装"),
                  "#317 E5：DiscardLoaderDir 卡按钮文案为「撤销安装」");
            if (discardBtn != nullptr) discardBtn->click();
            QCoreApplication::processEvents();
            check(!QFileInfo::exists(targetLoaderDir) && discardBtn != nullptr &&
                      !discardBtn->isEnabled() && discardBtn->text() == QStringLiteral("已还原"),
                  "#317 E5：DiscardLoaderDir 删除加载器目录并置按钮为「已还原」");

            // 4) DeleteInstance：走启动器删除入口（桩模拟先取消、后确认），校验文案与状态。
            QStringList deleteCalls;
            bool allowDelete = false;
            controller->setDeleteInstanceHandler([&](const QString &instName) {
                deleteCalls.append(instName);
                return allowDelete;
            });
            AgentApprovalPolicy::AutoExecutedRecord recDelete;
            recDelete.id = QStringLiteral("e5-undo-delete");
            recDelete.sessionId = e5SessionId;
            recDelete.toolName = QStringLiteral("play.install");
            recDelete.displayName = QStringLiteral("新建实例");
            recDelete.summary = QStringLiteral("已自动创建实例「测试新实例」。");
            recDelete.undoKind = AgentApprovalPolicy::UndoKind::DeleteInstance;
            recDelete.undoHandle = QJsonObject{{QStringLiteral("instanceName"), QStringLiteral("e5-new-inst")}};
            controller->recordAutoExecutedForTest(recDelete);
            QCoreApplication::processEvents();
            AgentAutoExecutedCard *deleteCard = findAutoCard(recDelete.id);
            auto *deleteBtn = deleteCard != nullptr
                                  ? deleteCard->findChild<QPushButton *>(
                                        QStringLiteral("agentAutoExecutedUndoButton"))
                                  : nullptr;
            check(deleteBtn != nullptr && deleteBtn->text() == QStringLiteral("删除此实例"),
                  "#317 E5：DeleteInstance 卡按钮文案为「删除此实例」");
            if (deleteBtn != nullptr) deleteBtn->click();  // 用户取消确认框
            QCoreApplication::processEvents();
            check(deleteCalls == QStringList{QStringLiteral("e5-new-inst")} &&
                      deleteBtn != nullptr && deleteBtn->isEnabled(),
                  "#317 E5：DeleteInstance 取消确认框后不标记已还原");
            allowDelete = true;
            if (deleteBtn != nullptr) deleteBtn->click();  // 用户确认删除
            QCoreApplication::processEvents();
            check(deleteCalls.size() == 2 && deleteBtn != nullptr &&
                      !deleteBtn->isEnabled() && deleteBtn->text() == QStringLiteral("已还原"),
                  "#317 E5：DeleteInstance 确认后调到删除入口并置为「已还原」");
            controller->setDeleteInstanceHandler({});

            // 5) 会话重载持久化：新建空会话清场后切回，卡片和还原状态都完整保留。
            emit page->newSessionRequested();
            QCoreApplication::processEvents();
            check(page->findChildren<AgentAutoExecutedCard *>().isEmpty(),
                  "#317 E5：切到新会话后旧会话的已自动执行卡清空");
            controller->selectSessionForTest(e5SessionId);
            QCoreApplication::processEvents();
            AgentAutoExecutedCard *reloadedBackup = findAutoCard(recBackup.id);
            AgentAutoExecutedCard *reloadedFail = findAutoCard(recBackupFail.id);
            AgentAutoExecutedCard *reloadedDelete = findAutoCard(recDelete.id);
            auto *reloadedBackupBtn = reloadedBackup != nullptr
                                          ? reloadedBackup->findChild<QPushButton *>(
                                                QStringLiteral("agentAutoExecutedUndoButton"))
                                          : nullptr;
            auto *reloadedFailBtn = reloadedFail != nullptr
                                        ? reloadedFail->findChild<QPushButton *>(
                                              QStringLiteral("agentAutoExecutedUndoButton"))
                                        : nullptr;
            auto *reloadedFailErr = reloadedFail != nullptr
                                        ? reloadedFail->findChild<QLabel *>(
                                              QStringLiteral("agentAutoExecutedError"))
                                        : nullptr;
            auto *reloadedDeleteBtn = reloadedDelete != nullptr
                                          ? reloadedDelete->findChild<QPushButton *>(
                                                QStringLiteral("agentAutoExecutedUndoButton"))
                                          : nullptr;
            check(reloadedBackupBtn != nullptr && !reloadedBackupBtn->isEnabled() &&
                      reloadedBackupBtn->text() == QStringLiteral("已还原") &&
                      reloadedDeleteBtn != nullptr && !reloadedDeleteBtn->isEnabled() &&
                      reloadedFailBtn != nullptr && reloadedFailBtn->isEnabled() &&
                      reloadedFailErr != nullptr && !reloadedFailErr->isHidden(),
                  "#317 E5：重开会话后已自动执行卡、已还原禁用态与失败原因均完整保留");

            QDir(backupInstDir).removeRecursively();
            QDir(AppPaths::versionDir(loaderInst)).removeRecursively();
            QDir(targetLoaderDir).removeRecursively();
        }

        // #317 E5 顺序：实时执行与重开会话后的消息、工具卡与「已自动执行」卡顺序完全一致；
        // 「已自动执行」卡紧跟在同 call.id 的工具卡后，不再全部堆到会话末尾。
        {
            emit page->newSessionRequested();
            QCoreApplication::processEvents();
            controller->beginCrashIncidentForTest(QStringLiteral("mw-e5|crash.txt"));
            controller->setPermissionMode(AgentPermissionMode::Full);

            const auto captureStreamOrder = [page]() -> QStringList {
                QStringList order;
                const auto views = page->findChildren<AgentMessageView *>();
                if (views.isEmpty()) return order;
                QWidget *host = views.constFirst()->parentWidget();
                auto *layout = host != nullptr ? qobject_cast<QVBoxLayout *>(host->layout()) : nullptr;
                if (layout == nullptr) return order;
                for (int i = 0; i < layout->count(); ++i) {
                    QWidget *w = layout->itemAt(i) != nullptr ? layout->itemAt(i)->widget() : nullptr;
                    if (auto *m = qobject_cast<AgentMessageView *>(w)) {
                        order.append(QStringLiteral("msg:") + m->messageId());
                    } else if (auto *t = qobject_cast<AgentToolCard *>(w)) {
                        order.append(QStringLiteral("tool:") + t->cardId());
                    } else if (auto *a = qobject_cast<AgentAutoExecutedCard *>(w)) {
                        order.append(QStringLiteral("auto:") + a->cardId());
                    }
                }
                return order;
            };

            // 第 1 轮：先只读取证，再在完全访问下自动批准计划，产出 toolCard + autoExecutedCard，随后模型给出回复。
            Agent::ToolCall orderEvidence;
            orderEvidence.id = QStringLiteral("mw-e5-order-ev");
            orderEvidence.name = QStringLiteral("logs.tail");
            orderEvidence.arguments = QJsonObject{{QStringLiteral("lines"), 5}};
            Agent::ToolCall orderPlan;
            orderPlan.id = QStringLiteral("mw-e5-order-plan");
            orderPlan.name = QStringLiteral("workflow.submitPlan");
            orderPlan.arguments = QJsonObject{
                {QStringLiteral("goal"), QStringLiteral("检查顺序一致性")},
                {QStringLiteral("steps"),
                 QJsonArray{QJsonObject{{QStringLiteral("tool"), QStringLiteral("settings.set")},
                                        {QStringLiteral("arguments"),
                                         QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                                                     {QStringLiteral("value"), QStringLiteral("4096")}}},
                                        {QStringLiteral("reason"), QStringLiteral("调内存")}},
                            QJsonObject{{QStringLiteral("tool"), QStringLiteral("logs.tail")},
                                        {QStringLiteral("arguments"), QJsonObject{}},
                                        {QStringLiteral("reason"), QStringLiteral("查看日志")},
                                        {QStringLiteral("verify"), true}}}}};
            fake.script = {orderEvidence, orderPlan};
            controller->sendForTest(QStringLiteral("第 1 轮：取证并给出修复计划"));
            check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
                  "#317 E5 顺序：第 1 轮脚本化计划调用完成");

            // 第 2 轮：普通只读工具调用 + 回复，用来验证第 1 轮的卡留在第 1 轮原位，不会沉到第 2 轮之后。
            Agent::ToolCall orderLog;
            orderLog.id = QStringLiteral("mw-e5-order-log");
            orderLog.name = QStringLiteral("logs.tail");
            orderLog.arguments = QJsonObject{{QStringLiteral("lines"), 10}};
            fake.script = {orderLog};
            controller->sendForTest(QStringLiteral("第 2 轮：再看日志"));
            check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
                  "#317 E5 顺序：第 2 轮脚本化日志调用完成");
            QCoreApplication::processEvents();

            const QString orderSessionId = controller->currentSessionId();
            const QStringList liveOrder = captureStreamOrder();
            const qsizetype evToolIdx = liveOrder.indexOf(QStringLiteral("tool:mw-e5-order-ev"));
            const qsizetype planToolIdx = liveOrder.indexOf(QStringLiteral("tool:mw-e5-order-plan"));
            const qsizetype planAutoIdx = liveOrder.indexOf(QStringLiteral("auto:mw-e5-order-plan"));
            const qsizetype logToolIdx = liveOrder.indexOf(QStringLiteral("tool:mw-e5-order-log"));
            check(evToolIdx >= 0 && planToolIdx > evToolIdx && planAutoIdx == planToolIdx + 1 &&
                      logToolIdx > planAutoIdx && logToolIdx < liveOrder.size() - 1,
                  "#317 E5 顺序：实时流里已自动执行卡紧跟对应工具卡，且停在各自回合原位",
                  liveOrder.join(QStringLiteral(" -> ")));

            emit page->newSessionRequested();
            QCoreApplication::processEvents();
            controller->selectSessionForTest(orderSessionId);
            QCoreApplication::processEvents();
            const QStringList reloadedOrder = captureStreamOrder();
            check(reloadedOrder == liveOrder,
                  "#317 E5 顺序：重开会话后消息、工具卡与已自动执行卡的顺序与实时一致",
                  QStringLiteral("live=[%1] reloaded=[%2]")
                      .arg(liveOrder.join(QLatin1Char(',')), reloadedOrder.join(QLatin1Char(','))));
        }

        QObject::disconnect(autoConn);
        controller->setPermissionMode(AgentPermissionMode::Auto);

    }

    // #280 C1-3：崩溃卡片判重、crashKey 补写、会话内进急救、回合结束新崩溃（含活动事务拦截）、
    // 以及 workflow.startNewIncident（不弹卡、保留 Auto-safe 与对话记录）。
    {
        const QString instId = QStringLiteral("mw-c13-inst");
        const QString instDir = AppPaths::versionDir(instId);
        const QString crashDir = instDir + QStringLiteral("/crash-reports");
        QDir().mkpath(crashDir);
        QDir().mkpath(instDir + QStringLiteral("/mods"));
        QDir().mkpath(instDir + QStringLiteral("/logs"));
        {
            QFile jar(instDir + QStringLiteral("/mods/sample.jar"));
            if (jar.open(QIODevice::WriteOnly)) {
                jar.write("jar");
                jar.close();
            }
            QFile logFile(instDir + QStringLiteral("/logs/latest.log"));
            if (logFile.open(QIODevice::WriteOnly)) {
                logFile.write("[10:00:00] [main/INFO]: Starting\n");
                logFile.close();
            }
        }
        const auto writeCrashReport = [&](const QString &fileName, const QDateTime &mtime) {
            QFile f(crashDir + QLatin1Char('/') + fileName);
            if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                f.write("---- Minecraft Crash Report ----\n"
                        "Description: Initializing game\n"
                        "java.lang.OutOfMemoryError: Java heap space\n");
                f.close();
            }
            QFile touch(crashDir + QLatin1Char('/') + fileName);
            if (touch.open(QIODevice::ReadWrite)) {
                touch.setFileTime(mtime, QFileDevice::FileModificationTime);
                touch.close();
            }
        };
        const auto noticeText = [&] {
            auto *label = page->findChild<QLabel *>(QStringLiteral("agentNoticeText"));
            return label != nullptr ? label->text() : QString();
        };
        const auto sessionCount = [&] {
            QList<AgentSessionMeta> list;
            controller->sessionStore()->list(&list, nullptr);
            return list.size();
        };

        AgentInstanceInfo inst;
        inst.id = instId;
        inst.name = QStringLiteral("C1-3 测试实例");
        inst.gameRootId = AgentInstanceLocks::gameRootId(QDir::tempPath());
        controller->setInstanceListProvider([inst] { return QList<AgentInstanceInfo>{inst}; });
        controller->setInstanceContextProvider([inst] { return inst; });
        AgentRepairState::Store states;

        QCoreApplication::instance()->setProperty("wtfml.suppressAgentPrompt", true);

        // (A) 卡片判重（Q13）：同一次崩溃点两次卡片 → 会话数不变，当前会话仍是第一次那条。
        const QString keyA = AgentCrashSnapshot::crashKey(
            instId, QStringLiteral("crash-c13-dup.txt"));
        check(controller->askAboutCrash(QStringLiteral("OOM A"), instId, keyA),
              "C1-3 卡片判重：第一次点崩溃卡片开会话");
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "C1-3 卡片判重：第一轮跑完");
        const QString firstCrashSession = controller->currentSessionId();
        const int countAfterFirst = sessionCount();
        check(controller->askAboutCrash(QStringLiteral("OOM A"), instId, keyA),
              "C1-3 卡片判重：当前就在这条会话上再点同一张卡片");
        check(sessionCount() == countAfterFirst &&
                  controller->currentSessionId() == firstCrashSession,
              "C1-3 卡片判重：同崩溃点两次不新建会话",
              QStringLiteral("count=%1/%2").arg(sessionCount()).arg(countAfterFirst));

        // 切走后再点同一张卡片：仍切回第一次建的那条，不新建。
        emit page->newSessionRequested();
        QCoreApplication::processEvents();
        const int countAfterBlank = sessionCount();
        check(controller->askAboutCrash(QStringLiteral("OOM A"), instId, keyA),
              "C1-3 卡片判重：切走后再点同一崩溃卡片");
        check(controller->currentSessionId() == firstCrashSession &&
                  sessionCount() <= countAfterBlank,
              "C1-3 卡片判重：切回第一次建的那条会话、不新建",
              controller->currentSessionId());

        // (B) crashKey 补写：卡片用 exit@ 建会话 → 会话内 crashSnapshot 返回同一次崩溃的报告文件名
        //     → crashKey 改成报告形式 → 再点同一次崩溃的卡片切回这条会话、不新建。
        const QDateTime exitAt = QDateTime::currentDateTimeUtc().addSecs(-30);
        const QString exitKey = AgentCrashSnapshot::crashKey(instId, QString(), exitAt);
        const QString reportName = QStringLiteral("crash-c13-backfill.txt");
        writeCrashReport(reportName, exitAt);
        check(controller->askAboutCrash(QStringLiteral("OOM backfill"), instId, exitKey),
              "C1-3 crashKey 补写：卡片以 exit@ 建会话");
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "C1-3 crashKey 补写：卡片首轮跑完");
        const QString backfillSession = controller->currentSessionId();
        check(controller->repairStateForTest().crashKey == exitKey,
              "C1-3 crashKey 补写：初始 crashKey 为 exit@ 形式",
              controller->repairStateForTest().crashKey);

        Agent::ToolCall snapBackfill;
        snapBackfill.id = QStringLiteral("mw-c13-snap-backfill");
        snapBackfill.name = QStringLiteral("diagnostics.crashSnapshot");
        snapBackfill.arguments = QJsonObject{{QStringLiteral("reportId"), reportName}};
        fake.script = {snapBackfill};
        controller->sendForTest(QStringLiteral("查看这份崩溃报告"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "C1-3 crashKey 补写：会话内 crashSnapshot 跑完");
        const QString expectedReportKey = AgentCrashSnapshot::crashKey(instId, reportName);
        AgentRepairState::State backfilledState;
        check(states.load(backfillSession, &backfilledState) &&
                  backfilledState.crashKey == expectedReportKey,
              "C1-3 crashKey 补写：state.crashKey 补写成报告形式",
              backfilledState.crashKey);

        // 切去新会话后，用报告形式 crashKey 再点同一崩溃卡片 → 切回 backfillSession、不新建。
        emit page->newSessionRequested();
        QCoreApplication::processEvents();
        const int countBeforeReclick = sessionCount();
        check(controller->askAboutCrash(QStringLiteral("OOM backfill"), instId, expectedReportKey),
              "C1-3 crashKey 补写：以补写后的报告键再点卡片");
        check(controller->currentSessionId() == backfillSession &&
                  sessionCount() <= countBeforeReclick,
              "C1-3 crashKey 补写：判重以补写后的值为准，切回原会话不新建",
              controller->currentSessionId());

        // (C) 新的崩溃（回合结束自动开始 new_crash，不弹卡，Auto-safe 保留且事务绑定清空，对话保留）。
        if (!controller->autoSafeEnabledForTest()) {
            controller->setPermissionMode(AgentPermissionMode::Auto);
        }
        check(controller->autoSafeEnabledForTest(), "C1-3 新崩溃：先打开 Auto-safe");
        const QString beforeNewCrashIncident = controller->repairStateForTest().incidentId;
        const QString newerReport = QStringLiteral("crash-c13-newer.txt");
        writeCrashReport(newerReport, QDateTime::currentDateTimeUtc().addSecs(120));
        Agent::ToolCall snapNewer;
        snapNewer.id = QStringLiteral("mw-c13-snap-newer");
        snapNewer.name = QStringLiteral("diagnostics.crashSnapshot");
        snapNewer.arguments = QJsonObject{{QStringLiteral("reportId"), newerReport}};
        fake.script = {snapNewer};
        int approvalsDuringNewCrash = 0;
        const QMetaObject::Connection approvalConn = QObject::connect(
            controller->loop(), &AgentLoop::approvalRequested, controller,
            [&] { ++approvalsDuringNewCrash; });
        controller->sendForTest(QStringLiteral("刚才又崩了一次"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "C1-3 新崩溃：回合跑完");
        QObject::disconnect(approvalConn);
        AgentRepairState::State afterNewCrash;
        check(approvalsDuringNewCrash == 0 &&
                  states.load(backfillSession, &afterNewCrash) &&
                  afterNewCrash.incidentId != beforeNewCrashIncident &&
                  afterNewCrash.incidentReason == QStringLiteral("new_crash") &&
                  afterNewCrash.crashKey == AgentCrashSnapshot::crashKey(instId, newerReport) &&
                  controller->autoSafeEnabledForTest() &&
                  controller->autoSafeTransactionForTest().first.isEmpty() &&
                  noticeText() == QStringLiteral("检测到新的崩溃，已按新问题处理；之前的对话保留。"),
              "C1-3 新崩溃：回合结束自动 new_crash、不弹卡、Auto-safe 保留、出定稿通知",
              afterNewCrash.incidentReason + QLatin1Char('/') + afterNewCrash.crashKey +
                  QLatin1Char('/') + noticeText());

        // (D) 新的崩溃遇上活动事务：回合结束不自动开始新处置、不出通知。
        Agent::ToolCall beginTx;
        beginTx.id = QStringLiteral("mw-c13-begin-tx");
        beginTx.name = QStringLiteral("repair.begin");
        beginTx.arguments = QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
        fake.script = {beginTx};
        controller->sendForTest(QStringLiteral("先开个修复事务"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }, 15000),
              "C1-3 活动事务挡新崩溃：Auto-safe 下开完事务");
        const QString txIncidentId = controller->repairStateForTest().incidentId;
        const QString txId = controller->repairStateForTest().transactionId;
        check(txId.startsWith(QStringLiteral("tx-")),
              "C1-3 活动事务挡新崩溃：事务已落进状态", txId);

        const QString evenNewerReport = QStringLiteral("crash-c13-tx-blocked.txt");
        writeCrashReport(evenNewerReport, QDateTime::currentDateTimeUtc().addSecs(240));
        Agent::ToolCall snapWhileTx;
        snapWhileTx.id = QStringLiteral("mw-c13-snap-tx");
        snapWhileTx.name = QStringLiteral("diagnostics.crashSnapshot");
        snapWhileTx.arguments = QJsonObject{{QStringLiteral("reportId"), evenNewerReport}};
        fake.script = {snapWhileTx};
        controller->sendForTest(QStringLiteral("事务期间再看一次崩溃"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "C1-3 活动事务挡新崩溃：回合跑完");
        AgentRepairState::State blockedState;
        check(states.load(backfillSession, &blockedState) &&
                  blockedState.incidentId == txIncidentId &&
                  blockedState.crashKey == AgentCrashSnapshot::crashKey(instId, newerReport) &&
                  noticeText() != QStringLiteral("检测到新的崩溃，已按新问题处理；之前的对话保留。"),
              "C1-3 活动事务挡新崩溃：有活动事务时不自动新处置、不出通知",
              blockedState.incidentId + QLatin1Char('/') + noticeText());

        // (E) workflow.startNewIncident：不弹卡，下一工具看到新 incidentId，计划清空，
        //     Auto-safe 保留且事务绑定清空，对话保留，出定稿通知。
        AgentPlanStep dummyBegin;
        dummyBegin.tool = QStringLiteral("repair.begin");
        dummyBegin.arguments =
            QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}};
        dummyBegin.reason = QStringLiteral("开事务");
        AgentPlanStep dummyStep;
        dummyStep.tool = QStringLiteral("logs.search");
        dummyStep.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("ERR")}};
        dummyStep.reason = QStringLiteral("查日志");
        dummyStep.verify = true;
        QString dummyProblem;
        const bool oldPlanOk = controller->workflow()->submitPlan(
            QStringLiteral("旧问题计划"), {dummyBegin, dummyStep}, &dummyProblem);
        controller->workflow()->approvePlan(true);
        check(oldPlanOk && controller->workflow()->planApproved(),
              "C1-3 新问题：调用前已有已批准的旧计划", dummyProblem);
        const QString beforeNewProbId = controller->repairStateForTest().incidentId;
        AgentSession beforeSess;
        controller->sessionStore()->load(backfillSession, &beforeSess);
        const qsizetype msgCountBefore = beforeSess.messages.size();

        Agent::ToolCall startNew;
        startNew.id = QStringLiteral("mw-c13-start-new");
        startNew.name = QStringLiteral("workflow.startNewIncident");
        startNew.arguments = QJsonObject{{QStringLiteral("summary"), QStringLiteral("改查光影帧率")}};
        Agent::ToolCall afterNewRead;
        afterNewRead.id = QStringLiteral("mw-c13-after-new");
        afterNewRead.name = QStringLiteral("logs.search");
        afterNewRead.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("Starting")}};
        fake.script = {startNew, afterNewRead};
        int approvalsDuringNewProb = 0;
        // 这一发的结局要留痕：失败时只知道「没换处置」不够，得知道工具到底回了什么。
        QString startNewStatus;
        const QMetaObject::Connection probToolConn = QObject::connect(
            controller->loop(), &AgentLoop::toolCallFinished, controller,
            [&](const Agent::ToolCall &call, const AgentToolResult &result) {
                if (call.id != startNew.id) return;
                startNewStatus =
                    (result.status == AgentToolResult::Status::Ok ? QStringLiteral("ok")
                                                                 : QStringLiteral("not-ok")) +
                    QLatin1Char('|') + result.summary.left(200) +
                    QLatin1Char('|') + result.error.message.left(200);
            });
        const QMetaObject::Connection probApprovalConn = QObject::connect(
            controller->loop(), &AgentLoop::approvalRequested, controller,
            [&] { ++approvalsDuringNewProb; });
        controller->sendForTest(QStringLiteral("换个问题，帮我看看光影为什么掉帧"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "C1-3 新问题：startNewIncident + 下一次工具调用跑完");
        QObject::disconnect(probApprovalConn);
        QObject::disconnect(probToolConn);

        AgentRepairState::State afterNewProb;
        AgentSession afterSess;
        controller->sessionStore()->load(backfillSession, &afterSess);
        const bool newProbLoaded = states.load(backfillSession, &afterNewProb);
        // 失败时逐格给出每一条判据的实测值：这一条断言里有九个子条件，只印两个值定位不到。
        const QString newProbDetail = QStringList{
            QStringLiteral("load=%1").arg(newProbLoaded ? 1 : 0),
            QStringLiteral("incident=%1→%2").arg(beforeNewProbId, afterNewProb.incidentId),
            QStringLiteral("reason=%1").arg(afterNewProb.incidentReason),
            QStringLiteral("planSteps=%1").arg(int(controller->workflow()->planSteps().size())),
            QStringLiteral("approved=%1").arg(controller->workflow()->planApproved() ? 1 : 0),
            QStringLiteral("autoSafe=%1").arg(controller->autoSafeEnabledForTest() ? 1 : 0),
            QStringLiteral("tx=%1").arg(controller->autoSafeTransactionForTest().first),
            QStringLiteral("msgs=%1→%2").arg(msgCountBefore).arg(afterSess.messages.size()),
            QStringLiteral("approvals=%1").arg(approvalsDuringNewProb),
            QStringLiteral("startNew=%1").arg(startNewStatus),
            QStringLiteral("notice=%1").arg(noticeText()),
        }.join(QStringLiteral(" | "));
        check(approvalsDuringNewProb == 0 &&
                  newProbLoaded &&
                  afterNewProb.incidentId != beforeNewProbId &&
                  afterNewProb.incidentReason == QStringLiteral("user_new_problem") &&
                  controller->workflow()->planSteps().isEmpty() &&
                  !controller->workflow()->planApproved() &&
                  controller->autoSafeEnabledForTest() &&
                  controller->autoSafeTransactionForTest().first.isEmpty() &&
                  afterSess.messages.size() > msgCountBefore &&
                  noticeText() == QStringLiteral("已按新问题处理；之前的对话保留。"),
              "C1-3 新问题：无审批卡、新 incidentId、计划清空、Auto-safe 保留并清事务绑定、对话保留、出定稿通知",
              newProbDetail);

        // (F) 会话内首次发现崩溃：并入当前处置、不换 incidentId、系统提示不变、出定稿通知（#317 E3）。
        emit page->newSessionRequested();
        QCoreApplication::processEvents();
        const QString genIncidentId = controller->repairStateForTest().incidentId;
        Agent::ToolCall snapInGeneral;
        snapInGeneral.id = QStringLiteral("mw-c13-snap-gen");
        snapInGeneral.name = QStringLiteral("diagnostics.crashSnapshot");
        snapInGeneral.arguments = QJsonObject{{QStringLiteral("reportId"), reportName}};
        fake.script = {snapInGeneral};
        controller->sendForTest(QStringLiteral("帮我看看为什么起不来"));
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }),
              "C1-3 general→急救：回合跑完");
        AgentRepairState::State genAfter;
        check(states.load(controller->currentSessionId(), &genAfter) &&
                  genAfter.incidentId == genIncidentId &&
                  genAfter.crashKey == expectedReportKey &&
                  genAfter.skill == QStringLiteral("general") &&
                  noticeText() == QStringLiteral("已按崩溃急救流程处理。"),
              "C1-3 发现崩溃：写 crashKey、incidentId 与系统提示不变、出定稿通知",
              genAfter.skill + QLatin1Char('/') + genAfter.crashKey + QLatin1Char('/') +
                  noticeText());

        // 收尾：滚掉前面测试开的事务、关闭 Auto-safe 并清理测试实例目录。
        AgentRepairTransactionStore().updateState(txId, QStringLiteral("rolled_back"), {}, nullptr);
        QCoreApplication::instance()->setProperty("wtfml.suppressAgentPrompt", false);
        QCoreApplication::processEvents();
        QDir(instDir).removeRecursively();
    }

    // 修复事务提交（#208）：设置条目缺 `old`/`new`、旧值被外部改过、写入失败，三种都得当场
    // 失败并把前面已应用的设置写回旧值。以前只在 EXCLUDE_FROM_ALL 的评测程序里验，CI 跑不到；
    // mw_check 已经直接编 AgentRepairRunner.cpp，数据目录也是沙箱。
    {
        const auto commitScenario = [](const QJsonObject &settings, const QJsonObject &current,
                                       QList<QPair<QString, QJsonValue>> *applied,
                                       QString *problem) {
            AgentRepairTransactionStore store;
            AgentRepairTransactionRecord record;
            record.id = AgentRepairTransactionStore::newId();
            record.instanceId = QStringLiteral("mw-check-instance");
            record.workspaceId = QStringLiteral("mw-check-workspace");
            record.state = QStringLiteral("ready");
            record.settings = settings;
            QString storeProblem;
            if (!store.create(record, &storeProblem) ||
                !store.setVerification(record.id, QJsonObject{{QStringLiteral("ok"), true}},
                                       &storeProblem)) {
                if (problem != nullptr) *problem = storeProblem;
                return QStringLiteral("store-failed");
            }
            AgentRepairRunner runner(
                nullptr,
                [applied](const QString &key, const QJsonValue &value, QString *) {
                    if (applied != nullptr) applied->append({key, value});
                    return true;
                },
                [current](const QString &key) { return current.value(key); });
            QString commitProblem;
            if (runner.finish(record.id, true, {}, &commitProblem)) return QStringLiteral("committed");
            if (problem != nullptr) *problem = commitProblem;
            AgentRepairTransactionRecord after;
            return store.load(record.id, &after, nullptr) ? after.state
                                                          : QStringLiteral("load-failed");
        };

        // (a) 只有一条缺 `old`：拒绝提交，一个都没应用。
        {
            QList<QPair<QString, QJsonValue>> applied;
            QString commitProblem;
            const QString state = commitScenario(
                QJsonObject{{QStringLiteral("memory.auto"),
                             QJsonObject{{QStringLiteral("new"), true}}}},
                QJsonObject{}, &applied, &commitProblem);
            check(state == QStringLiteral("failed") &&
                      commitProblem.contains(QStringLiteral("事务记录不完整")) && applied.isEmpty(),
                  "修复事务提交：设置缺 old 时拒绝提交、一条都没应用", commitProblem);
        }

        // (b) 第一条完整、第二条缺 `old`：第一条先应用，随后被写回旧值。
        {
            QList<QPair<QString, QJsonValue>> applied;
            QString commitProblem;
            const QString state = commitScenario(
                QJsonObject{{QStringLiteral("memory.auto"),
                             QJsonObject{{QStringLiteral("old"), false},
                                         {QStringLiteral("new"), true}}},
                            {QStringLiteral("memory.xmx"),
                             QJsonObject{{QStringLiteral("new"), 8192}}}},
                QJsonObject{{QStringLiteral("memory.auto"), false},
                            {QStringLiteral("memory.xmx"), 4096}},
                &applied, &commitProblem);
            check(state == QStringLiteral("failed") &&
                      commitProblem.contains(QStringLiteral("事务记录不完整")) &&
                      applied.size() == 2 && applied.at(0).second.toBool() &&
                      !applied.at(1).second.toBool(),
                  "修复事务提交：记录缺 old 时，前面已应用的新设置写回旧值", commitProblem);
        }

        // (c) 两条都完整，但第二条的当前值已被外部改过：第一条也要回滚。
        {
            QList<QPair<QString, QJsonValue>> applied;
            QString commitProblem;
            const QString state = commitScenario(
                QJsonObject{{QStringLiteral("memory.auto"),
                             QJsonObject{{QStringLiteral("old"), false},
                                         {QStringLiteral("new"), true}}},
                            {QStringLiteral("memory.xmx"),
                             QJsonObject{{QStringLiteral("old"), 4096},
                                         {QStringLiteral("new"), 8192}}}},
                QJsonObject{{QStringLiteral("memory.auto"), false},
                            {QStringLiteral("memory.xmx"), 9999}},
                &applied, &commitProblem);
            check(state == QStringLiteral("failed") &&
                      commitProblem.contains(QStringLiteral("已被外部修改")) &&
                      applied.size() == 2 && applied.at(0).second.toBool() &&
                      !applied.at(1).second.toBool(),
                  "修复事务提交：旧值被外部改过时，前面已应用的设置也写回旧值", commitProblem);
        }
    }

    // ---------- C2-3：修复提交前的原文件备份（repair.commit），以及回滚出口 ----------
    //
    // 提交先把原文件写成一份启动器 Files 备份并发布，发布成功之前不碰原实例；
    // 重放失败用这份备份回滚：成功就删掉，失败就保留并在错误里给 backupId。
    {
        // 用本进程那份沙盒数据根：窗口在事件循环里可能把 AppPaths 切回当前文件夹，
        // 另开一个临时根会在 `waitFor` 期间被换掉，提交线程读到的实例目录就变了。
        const QString originalGameRoot = AppPaths::minecraftDir();
        AppPaths::setMinecraftDir(AppPaths::defaultMinecraftDir());
        const auto readBytes = [](const QString &path) {
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly)) return QByteArray();
            return file.readAll();
        };
        const auto writeBytes = [](const QString &path, const QByteArray &bytes) {
            QDir().mkpath(QFileInfo(path).absolutePath());
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        const auto sha1Text = [](const QByteArray &bytes) {
            return QString::fromLatin1(
                QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex());
        };
        struct CommitCase {
            QString instanceId;
            QString sourceRoot;
            QString workspaceVersion;
            QString transactionId;
        };
        const auto prepare = [&writeBytes](const QString &instanceId, CommitCase *out) {
            out->instanceId = instanceId;
            out->sourceRoot = AppPaths::versionDir(instanceId);
            QDir().mkpath(out->sourceRoot + QStringLiteral("/mods"));
            QDir().mkpath(out->sourceRoot + QStringLiteral("/config"));
            if (!writeBytes(out->sourceRoot + QStringLiteral("/mods/a.jar"), "OLD-A") ||
                !writeBytes(out->sourceRoot + QStringLiteral("/config/b.toml"), "OLD-B") ||
                !writeBytes(out->sourceRoot + QStringLiteral("/config/gone.toml"), "OLD-G")) {
                return false;
            }
            AgentWorkspaceStore workspaces;
            AgentWorkspaceRecord workspace;
            workspace.id = AgentWorkspaceStore::newId();
            workspace.sourceInstanceId = instanceId;
            workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
            workspace.rootPath = workspaces.workspaceRoot(workspace.id);
            workspace.status = QStringLiteral("ready");
            out->workspaceVersion =
                workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId;
            // 工作区：改 a.jar、删 gone.toml、新建 fix.jar（b.toml 不动）。
            if (!writeBytes(out->workspaceVersion + QStringLiteral("/mods/a.jar"), "NEW-A") ||
                !writeBytes(out->workspaceVersion + QStringLiteral("/config/b.toml"), "OLD-B") ||
                !writeBytes(out->workspaceVersion + QStringLiteral("/mods/fix.jar"), "FIX")) {
                return false;
            }
            AgentRepairTransactionRecord record;
            record.id = AgentRepairTransactionStore::newId();
            record.instanceId = instanceId;
            record.workspaceId = workspace.id;
            record.state = QStringLiteral("ready");
            record.scopes = QStringList{QStringLiteral("mods"), QStringLiteral("config")};
            record.settings = QJsonObject{
                {QStringLiteral("memory.xmx"),
                 QJsonObject{{QStringLiteral("old"), 4096}, {QStringLiteral("new"), 8192}}}};
            record.sessionId = QStringLiteral("mw-c2-3");
            record.sessionTitle = QStringLiteral("提交前备份");
            record.baseline = AgentRepairTransactionStore::captureBaseline(
                out->sourceRoot, record.scopes, nullptr);
            AgentRepairTransactionStore store;
            if (!workspaces.create(workspace, nullptr) || !store.create(record, nullptr) ||
                !store.setVerification(record.id, QJsonObject{{QStringLiteral("ok"), true}},
                                       nullptr)) {
                return false;
            }
            out->transactionId = record.id;
            return true;
        };
        struct CommitRun {
            AgentRepairFinishResult result;
            QString problem;
            QJsonObject current;
            QList<QPair<QString, QJsonValue>> applied;
            bool finished = false;
            bool started = false;
        };
        const auto runCommit = [](const CommitCase &item, CommitRun *run) {
            run->current = QJsonObject{{QStringLiteral("memory.xmx"), 4096}};
            AgentRepairRunner runner(
                nullptr,
                [run](const QString &key, const QJsonValue &value, QString *) {
                    run->applied.append({key, value});
                    run->current.insert(key, value);
                    return true;
                },
                [run](const QString &key) { return run->current.value(key); });
            run->started = runner.finish(
                item.transactionId, true,
                [run](const AgentRepairFinishResult &value) {
                    run->result = value;
                    run->finished = true;
                },
                &run->problem);
            if (!run->started) return false;
            return waitFor([run] { return run->finished; }, 20000);
        };
        const auto repairItems = [](const QString &instanceId) {
            QList<AgentBackups::Item> items;
            for (const AgentBackups::Item &item : AgentBackups::list(instanceId, nullptr)) {
                if (item.trigger == AgentBackups::kTriggerRepair) items.append(item);
            }
            return items;
        };

        // (a) 成功：原文件 + 新增文件 + 设置都进备份；事务目录里不再有 backups/。
        {
            CommitCase item;
            check(prepare(QStringLiteral("mw-commit-ok"), &item), "C2-3：提交夹具建好了");
            CommitRun run;
            check(runCommit(item, &run), "C2-3：提交跑完", run.problem);
            check(run.result.ok && run.result.committed && run.result.backupIds.size() == 1,
                  "★★ C2-3 提交成功并返回一份备份 id", run.result.problem);
            check(readBytes(item.sourceRoot + QStringLiteral("/mods/a.jar")) == "NEW-A" &&
                      !QFileInfo::exists(item.sourceRoot + QStringLiteral("/config/gone.toml")) &&
                      readBytes(item.sourceRoot + QStringLiteral("/mods/fix.jar")) == "FIX" &&
                      readBytes(item.sourceRoot + QStringLiteral("/config/b.toml")) == "OLD-B",
                  "C2-3 提交把差异重放到原实例");
            check(run.current.value(QStringLiteral("memory.xmx")).toInt() == 8192,
                  "C2-3 提交把设置写成新值");
            const QString legacyBackups = AgentPaths::transactionsDir() + QLatin1Char('/') +
                                          item.transactionId + QStringLiteral("/backups");
            check(!QFileInfo::exists(legacyBackups), "★ C2-3 不再往事务目录里写 backups/");
            const QList<AgentBackups::Item> items = repairItems(item.instanceId);
            check(items.size() == 1 &&
                      items.constFirst().backupId == run.result.backupIds.constFirst() &&
                      items.constFirst().transactionId == item.transactionId &&
                      items.constFirst().paths.size() == 2 &&
                      items.constFirst().added == QStringList{QStringLiteral("mods/fix.jar")} &&
                      items.constFirst().settings.size() == 1 &&
                      items.constFirst().sessionId == QStringLiteral("mw-c2-3"),
                  "★★ C2-3 备份清单：两个原文件、一个新增文件、一项设置、来源会话",
                  QString::number(items.size()));
            bool readable = false;
            const BackupFiles::Manifest manifest = items.isEmpty()
                ? BackupFiles::Manifest()
                : BackupFiles::readManifest(items.constFirst().path, &readable, nullptr);
            QString jarSha;
            for (const BackupFiles::FileRecord &file : manifest.files) {
                if (file.path == QStringLiteral("mods/a.jar")) jarSha = file.sha1;
            }
            check(readable && manifest.trigger == QStringLiteral("repair.commit") &&
                      manifest.transactionId == item.transactionId && !jarSha.isEmpty() &&
                      jarSha == sha1Text("OLD-A"),
                  "★ C2-3 备份里的 a.jar 是修复前的原文（sha1 对得上）");
            // D2-1：新增文件也要记 sha1 —— 还原只删内容没变的，玩家修完又改过的留着。
            check(manifest.addedHashes.value(QStringLiteral("mods/fix.jar")) == sha1Text("FIX"),
                  "★★ D2-1 修复备份给新增文件记下了 sha1",
                  manifest.addedHashes.value(QStringLiteral("mods/fix.jar")));
            {
                QList<BackupFiles::FilePayload> payload;
                check(AgentBackups::readFiles(items.constFirst(), nullptr, &payload),
                      "D2-1 读回修复备份的内容");
                check(writeBytes(item.sourceRoot + QStringLiteral("/mods/fix.jar"),
                                 "FIX+PLAYER"),
                      "D2-1 修复后玩家又改了新增的那个 jar");
                BackupFiles::Manifest safety;
                safety.root = QStringLiteral("files");
                safety.label = item.instanceId;
                safety.sourceInstanceId = item.instanceId;
                const BackupFiles::RestoreResult restored = BackupFiles::restoreFiles(
                    item.sourceRoot, payload, safety, items.constFirst().added,
                    items.constFirst().addedHashes);
                check(restored.ok &&
                          restored.keptModified == QStringList{QStringLiteral("mods/fix.jar")} &&
                          readBytes(item.sourceRoot + QStringLiteral("/mods/fix.jar")) ==
                              "FIX+PLAYER" &&
                          readBytes(item.sourceRoot + QStringLiteral("/mods/a.jar")) == "OLD-A",
                      "★★★ D2-1 撤销这次修复：玩家改过的新增文件留着，原文件照旧放回",
                      restored.keptModified.join(QLatin1Char(',')));
            }
        }

        // (b) 备份发布失败：整次不提交，原实例一个字节不动，已应用的设置写回旧值。
        {
            CommitCase item;
            check(prepare(QStringLiteral("mw-commit-nobackup"), &item),
                  "C2-3：发布失败夹具建好了");
            const QString filesRoot = BackupFiles::backupDir(BackupFiles::Kind::Files);
            QDir(filesRoot).removeRecursively();
            QDir().mkpath(QFileInfo(filesRoot).absolutePath());
            QFile blocker(filesRoot);
            check(blocker.open(QIODevice::WriteOnly), "C2-3：把备份根占成一个文件");
            blocker.write("x");
            blocker.close();
            CommitRun run;
            check(runCommit(item, &run), "C2-3：发布失败的提交也跑完了", run.problem);
            QFile::remove(filesRoot);
            check(!run.result.ok && run.result.backupIds.isEmpty(),
                  "★★ C2-3 备份发布失败 ⇒ 不提交、没有 backupId", run.result.problem);
            check(readBytes(item.sourceRoot + QStringLiteral("/mods/a.jar")) == "OLD-A" &&
                      readBytes(item.sourceRoot + QStringLiteral("/config/gone.toml")) == "OLD-G" &&
                      !QFileInfo::exists(item.sourceRoot + QStringLiteral("/mods/fix.jar")),
                  "★★★ C2-3 发布成功之前不碰原实例");
            check(run.current.value(QStringLiteral("memory.xmx")).toInt() == 4096 &&
                      run.applied.size() == 2 && run.applied.constLast().second.toInt() == 4096,
                  "C2-3 提交失败时已应用的设置写回旧值");
        }

        // (c) 备份发布后、重放前发现源文件被改：整次回滚，备份删掉，原实例不动。
        {
            CommitCase item;
            check(prepare(QStringLiteral("mw-commit-replay"), &item), "C2-3：重放失败夹具建好了");
            // gone.toml 是差异里的「删除」，提交前它却不见了 ⇒ 核基线失败。
            QFile::remove(item.sourceRoot + QStringLiteral("/config/gone.toml"));
            CommitRun run;
            check(runCommit(item, &run), "C2-3：重放失败的提交也跑完了", run.problem);
            check(!run.result.ok && run.result.backupIds.isEmpty(),
                  "★★ C2-3 重放前失败 ⇒ 不提交、没有 backupId", run.result.problem);
            check(readBytes(item.sourceRoot + QStringLiteral("/mods/a.jar")) == "OLD-A" &&
                      !QFileInfo::exists(item.sourceRoot + QStringLiteral("/mods/fix.jar")),
                  "C2-3 失败时原实例回到提交前");
            check(repairItems(item.instanceId).isEmpty(),
                  "★ C2-3 回滚成功的那份备份被删掉（不留在备份页里）");
            AgentRepairTransactionRecord after;
            check(AgentRepairTransactionStore().load(item.transactionId, &after, nullptr) &&
                      after.state == QStringLiteral("rolled_back") && after.backupPath.isEmpty(),
                  "C2-3 回滚成功后记录里不再指着一份已删的备份", after.state);
        }

        // (d) 回滚也失败：原文件是只读的，写不进也回不去 ⇒ 备份保留，错误里给 backupId。
        {
            CommitCase item;
            check(prepare(QStringLiteral("mw-commit-stuck"), &item), "C2-3：回滚失败夹具建好了");
            const QString jar = item.sourceRoot + QStringLiteral("/mods/a.jar");
            QFile::setPermissions(jar, QFileDevice::ReadOwner | QFileDevice::ReadUser);
            CommitRun run;
            check(runCommit(item, &run), "C2-3：回滚失败的提交也跑完了", run.problem);
            QFile::setPermissions(jar, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            check(!run.result.ok && run.result.backupIds.size() == 1,
                  "★★ C2-3 回滚失败时保留备份并把 backupId 交回去", run.result.problem);
            check(run.result.problem.contains(QStringLiteral("从快照恢复")),
                  "★ C2-3 错误里写明在哪里还原", run.result.problem);
            const QList<AgentBackups::Item> items = repairItems(item.instanceId);
            check(items.size() == 1 && items.constFirst().backupId == run.result.backupIds.constFirst(),
                  "C2-3 保留的那份备份能在备份页列出");
            AgentRepairTransactionRecord after;
            check(AgentRepairTransactionStore().load(item.transactionId, &after, nullptr) &&
                      !after.backupPath.isEmpty() &&
                      QFileInfo::exists(after.backupPath),
                  "C2-3 事务记录指向保留的那份备份");
        }

        // (e) 活动事务闸：智能体正在修复这个实例时，backup.restore 拒绝还原。
        {
            const QString gateInstance = QStringLiteral("mw-gate-instance");
            QDir().mkpath(AppPaths::versionDir(gateInstance));
            BackupFiles::Manifest manifest;
            manifest.root = QStringLiteral("files");
            manifest.label = gateInstance;
            manifest.sourceInstanceId = gateInstance;
            manifest.trigger = QStringLiteral("repair.commit");
            manifest.createdAt = QDateTime::currentDateTime();
            const QString filesRoot = BackupFiles::backupDir(BackupFiles::Kind::Files);
            QDir().mkpath(filesRoot);
            const BackupFiles::WriteResult written = BackupFiles::writeFilesBackup(
                manifest, {{QStringLiteral("options.txt"), QByteArray("x")}},
                filesRoot + QStringLiteral("/gate"));
            check(written.ok, "C2-3：闸夹具的备份写好了", written.problem);
            AgentRepairTransactionStore store;
            AgentRepairTransactionRecord active;
            active.id = AgentRepairTransactionStore::newId();
            active.instanceId = gateInstance;
            active.workspaceId = QStringLiteral("ws-gate");
            active.state = QStringLiteral("ready");
            check(store.create(active, nullptr), "C2-3：活动事务造好了");
            AgentLauncherHostImpl host(&window);
            QString snapshot;
            QString problem;
            const bool restored = host.restoreBackup(QStringLiteral("s1"), QStringLiteral("gate"),
                                                     &snapshot, &problem);
            check(!restored && problem.contains(QStringLiteral("智能体正在修复此实例")),
                  "★★ C2-3 有活动修复事务时 backup.restore 拒绝还原", problem);
            check(!QFileInfo::exists(AppPaths::versionDir(gateInstance) +
                                     QStringLiteral("/options.txt")),
                  "C2-3 被拒时一个文件都没落盘");
            store.updateState(active.id, QStringLiteral("rolled_back"), QString(), nullptr);
        }
        // (f) R1：空差异、无设置的提交是成功的空操作，不多出一份备份。
        {
            CommitCase item;
            item.instanceId = QStringLiteral("mw-commit-empty");
            item.sourceRoot = AppPaths::versionDir(item.instanceId);
            QDir().mkpath(item.sourceRoot + QStringLiteral("/mods"));
            check(writeBytes(item.sourceRoot + QStringLiteral("/mods/a.jar"), "OLD-A"),
                  "R1：空差异夹具的原文件写好了");
            AgentWorkspaceStore workspaces;
            AgentWorkspaceRecord workspace;
            workspace.id = AgentWorkspaceStore::newId();
            workspace.sourceInstanceId = item.instanceId;
            workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
            workspace.rootPath = workspaces.workspaceRoot(workspace.id);
            workspace.status = QStringLiteral("ready");
            item.workspaceVersion =
                workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId;
            // 工作区和原实例一模一样：差异为空。
            check(writeBytes(item.workspaceVersion + QStringLiteral("/mods/a.jar"), "OLD-A"),
                  "R1：空差异夹具的工作区和原文件一样");
            AgentRepairTransactionRecord record;
            record.id = AgentRepairTransactionStore::newId();
            record.instanceId = item.instanceId;
            record.workspaceId = workspace.id;
            record.state = QStringLiteral("ready");
            record.scopes = QStringList{QStringLiteral("mods")};
            record.baseline =
                AgentRepairTransactionStore::captureBaseline(item.sourceRoot, record.scopes, nullptr);
            AgentRepairTransactionStore store;
            check(workspaces.create(workspace, nullptr) && store.create(record, nullptr) &&
                      store.setVerification(record.id,
                                            QJsonObject{{QStringLiteral("ok"), true}}, nullptr),
                  "R1：空差异夹具的事务建好了");
            item.transactionId = record.id;
            CommitRun run;
            check(runCommit(item, &run), "R1：空差异的提交跑完了", run.problem);
            check(run.result.ok && run.result.committed && run.result.backupIds.isEmpty(),
                  "★★ R1 空差异、无设置的提交按成功返回，没有 backupId", run.result.problem);
            check(repairItems(item.instanceId).isEmpty(),
                  "★ R1 空差异的提交不多出一份备份");
            check(readBytes(item.sourceRoot + QStringLiteral("/mods/a.jar")) == "OLD-A",
                  "R1 空差异的提交不改原实例");
        }

        // (g) 空文件与新建子目录：0 字节的新增文件、落在源实例还没有的子目录里的新增文件都要能提交。
        //     以前 0 字节的 `write()` 返回 0 被当成失败、目录不存在时 QSaveFile 打不开，整批修复回滚。
        {
            CommitCase item;
            item.instanceId = QStringLiteral("mw-commit-newdir");
            item.sourceRoot = AppPaths::versionDir(item.instanceId);
            QDir().mkpath(item.sourceRoot + QStringLiteral("/mods"));
            check(writeBytes(item.sourceRoot + QStringLiteral("/mods/a.jar"), "OLD-A"),
                  "R3：新目录夹具的原文件写好了");
            AgentWorkspaceStore workspaces;
            AgentWorkspaceRecord workspace;
            workspace.id = AgentWorkspaceStore::newId();
            workspace.sourceInstanceId = item.instanceId;
            workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
            workspace.rootPath = workspaces.workspaceRoot(workspace.id);
            workspace.status = QStringLiteral("ready");
            item.workspaceVersion =
                workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId;
            // 工作区：原文件不动，新增一个 0 字节文件与一个落在新子目录里的文件。
            check(writeBytes(item.workspaceVersion + QStringLiteral("/mods/a.jar"), "OLD-A") &&
                      writeBytes(item.workspaceVersion + QStringLiteral("/mods/empty.jar"),
                                 QByteArray()) &&
                      writeBytes(item.workspaceVersion + QStringLiteral("/config/newmod/foo.toml"),
                                 "NEW"),
                  "R3：新目录夹具的工作区写好了");
            AgentRepairTransactionRecord record;
            record.id = AgentRepairTransactionStore::newId();
            record.instanceId = item.instanceId;
            record.workspaceId = workspace.id;
            record.state = QStringLiteral("ready");
            record.scopes = QStringList{QStringLiteral("mods"), QStringLiteral("config")};
            record.baseline = AgentRepairTransactionStore::captureBaseline(
                item.sourceRoot, record.scopes, nullptr);
            AgentRepairTransactionStore store;
            check(workspaces.create(workspace, nullptr) && store.create(record, nullptr) &&
                      store.setVerification(record.id, QJsonObject{{QStringLiteral("ok"), true}},
                                            nullptr),
                  "R3：新目录夹具的事务建好了");
            item.transactionId = record.id;
            CommitRun run;
            check(runCommit(item, &run), "R3：空文件与新目录的提交跑完了", run.problem);
            check(run.result.ok && run.result.committed,
                  "★★ R3 空文件与新建子目录的提交成功", run.result.problem);
            check(QFileInfo(item.sourceRoot + QStringLiteral("/mods/empty.jar")).isFile() &&
                      QFileInfo(item.sourceRoot + QStringLiteral("/mods/empty.jar")).size() == 0 &&
                      readBytes(item.sourceRoot + QStringLiteral("/config/newmod/foo.toml")) ==
                          "NEW" &&
                      readBytes(item.sourceRoot + QStringLiteral("/mods/a.jar")) == "OLD-A",
                  "★★ R3 提交把 0 字节文件与新子目录里的文件都落到原实例");
        }

        // (h) R2：450 个小文件全部进计划与备份；超过 512 MB 在计划阶段就报错、不弹确认。
        {
            const QString manyInstance = QStringLiteral("mw-backup-many");
            const QString configDir = AppPaths::versionDir(manyInstance) + QStringLiteral("/config");
            QDir().mkpath(configDir);
            for (int i = 0; i < 450; ++i) {
                QFile file(configDir + QStringLiteral("/f%1.toml").arg(i));
                if (file.open(QIODevice::WriteOnly)) file.write("x");
            }
            AgentLauncherHostImpl host(&window);
            AgentHostBackupPlan plan;
            QString problem;
            check(host.planBackup(manyInstance, QStringList{QStringLiteral("config")}, &plan,
                                  &problem) &&
                      plan.relativePaths.size() == 450,
                  "★★ R2 450 个小文件全部进计划（不再截到 400 个）", problem);
            QString backupId;
            check(host.createBackup(QStringLiteral("r2"), manyInstance, plan, &backupId, &problem),
                  "R2 450 个文件的备份建好了", problem);
            bool readable = false;
            const BackupFiles::Manifest manifest = BackupFiles::readManifest(
                BackupFiles::backupDir(BackupFiles::Kind::Files) + QLatin1Char('/') + backupId,
                &readable, nullptr);
            check(readable && manifest.files.size() == 450,
                  "★★ R2 450 个文件都进了备份", QString::number(manifest.files.size()));
        }

        // (i) R2 超限：计划阶段就报错，工具层不弹确认卡，也没有备份目录。
        {
            const QString hugeInstance = QStringLiteral("mw-backup-huge");
            const QString hugeDir = AppPaths::versionDir(hugeInstance) + QStringLiteral("/config");
            QDir().mkpath(hugeDir);
            const QString hugePath = hugeDir + QStringLiteral("/huge.jar");
            QFile huge(hugePath);
            check(huge.open(QIODevice::ReadWrite), "R2：513 MB 的假 jar 造好了");
            huge.resize(513LL * 1024 * 1024);
            huge.close();
            AgentLauncherHostImpl host(&window);
            AgentHostBackupPlan hugePlan;
            QString hugeProblem;
            check(!host.planBackup(hugeInstance, QStringList{QStringLiteral("config")}, &hugePlan,
                                   &hugeProblem) &&
                      hugeProblem.contains(QStringLiteral("超过 512 MB")),
                  "★★ R2 超过 512 MB 在计划阶段就报错", hugeProblem);
            AgentToolContext backupContext;
            backupContext.sessionId = QStringLiteral("r2");
            backupContext.instanceId = hugeInstance;
            AgentLauncherTools tools(&host, [&backupContext](QString *) { return backupContext; });
            Agent::ToolCall backupCall;
            backupCall.id = QStringLiteral("call-r2");
            backupCall.name = QStringLiteral("backup.create");
            backupCall.arguments =
                QJsonObject{{QStringLiteral("scopes"), QJsonArray{QStringLiteral("config")}},
                            {QStringLiteral("reason"), QStringLiteral("r2")}};
            const AgentToolResult backupResult = tools.invoke(backupCall);
            check(backupResult.status == AgentToolResult::Status::Error &&
                      !backupResult.approval.contains(QStringLiteral("approvalId")) &&
                      backupResult.summary.contains(QStringLiteral("超过 512 MB")),
                  "★★ R2 超过 512 MB 不出确认卡，直接报错", backupResult.summary);
            check(BackupFiles::listFilesBackups(hugeInstance).isEmpty(),
                  "R2 超限时没有备份目录");
            QFile::remove(hugePath);
        }

        AppPaths::setMinecraftDir(originalGameRoot);
    }

    // ---------- D2-4a：备份页「从快照恢复…」撤销智能体安装（resources.install） ----------
    {
        const QString originalGameRoot = AppPaths::minecraftDir();
        AppPaths::setMinecraftDir(AppPaths::defaultMinecraftDir());
        auto *backup = window.findChild<BackupController *>();
        check(backup != nullptr, "D2-4a：BackupController 在");
        if (backup != nullptr) {
            const auto runPicker = [&](const QString &instanceId, bool openConfirm,
                                       QStringList *pickerLines, QString *confirmTitle,
                                       QString *confirmBody, QStringList *confirmButtons) {
                ++g_modalHandlerGeneration;
                bool done = false;
                int stage = 0;
                QTimer driver;
                driver.setInterval(10);
                QObject::connect(&driver, &QTimer::timeout, [&] {
                    InlineMessageBox *box = currentPrompt();
                    if (box == nullptr) return;
                    if (stage == 0) {
                        QListWidget *list = box->listWidget();
                        if (list == nullptr) return;
                        pickerLines->clear();
                        for (int i = 0; i < list->count(); ++i) {
                            pickerLines->append(list->item(i)->text());
                        }
                        if (openConfirm && list->count() > 0) {
                            list->setCurrentRow(0);
                            stage = 1;
                            if (QPushButton *ok = box->buttonAt(0)) ok->click();
                        } else {
                            done = true;
                            driver.stop();
                            if (QPushButton *cancel = box->buttonAt(1)) {
                                cancel->click();
                            } else {
                                box->reject();
                            }
                        }
                        return;
                    }
                    if (stage == 1) {
                        if (box->listWidget() != nullptr) return;
                        if (auto *title = box->findChild<QLabel *>(InlineMessageBox::titleLabelName())) {
                            *confirmTitle = title->text();
                        }
                        if (auto *text = box->findChild<QLabel *>(InlineMessageBox::textLabelName())) {
                            *confirmBody = text->text();
                        }
                        confirmButtons->clear();
                        for (int i = 0;; ++i) {
                            QPushButton *btn = box->buttonAt(i);
                            if (btn == nullptr) break;
                            confirmButtons->append(btn->text());
                        }
                        done = true;
                        driver.stop();
                        if (QPushButton *cancel = box->buttonAt(1)) {
                            cancel->click();
                        } else {
                            box->reject();
                        }
                    }
                });
                driver.start();
                backup->restoreInstance(instanceId);
                const bool finished = waitFor([&] { return done; }, 10000);
                driver.stop();
                return finished;
            };

            const QString fakeSha1 = QStringLiteral("0123456789abcdef0123456789abcdef01234567");

            // (a) 有 title、2 个 added：选择框行文字 + 确认框标题/按钮/正文均为定稿句。
            {
                const QString inst = QStringLiteral("mw-d24a-titled");
                QDir().mkpath(AppPaths::versionDir(inst));
                QString backupId, writeProblem;
                check(AgentBackups::writeResourceInstall(
                          inst, QStringLiteral("d24a-s1"), QStringLiteral("装模组"),
                          QStringLiteral("Sodium"),
                          {QStringLiteral("mods/sodium-0.6.jar"), QStringLiteral("mods/fabric-api.jar")},
                          {{QStringLiteral("mods/sodium-0.6.jar"), fakeSha1},
                           {QStringLiteral("mods/fabric-api.jar"), fakeSha1}},
                          &backupId, &writeProblem),
                      "D2-4a：写好带 title 的 resources.install 备份", writeProblem);
                QStringList pickerLines, confirmButtons;
                QString confirmTitle, confirmBody;
                check(runPicker(inst, true, &pickerLines, &confirmTitle, &confirmBody, &confirmButtons),
                      "D2-4a：打开选择框并进入撤销确认框");
                const QRegularExpression multiRe(
                    QStringLiteral("^智能体安装：Sodium 等 2 个文件（\\d{4}-\\d{2}-\\d{2} \\d{2}:\\d{2}）$"));
                check(pickerLines.size() == 1 && multiRe.match(pickerLines.constFirst()).hasMatch(),
                      "★★★ D2-4a 选择框出现「智能体安装：Sodium 等 2 个文件（时间）」",
                      pickerLines.join(QStringLiteral(" | ")));
                check(confirmTitle == QStringLiteral("撤销智能体安装"),
                      "★★ D2-4a 确认框标题为「撤销智能体安装」", confirmTitle);
                check(confirmButtons == QStringList({QStringLiteral("撤销"), QStringLiteral("取消")}),
                      "★★ D2-4a 确认框按钮为「撤销 / 取消」",
                      confirmButtons.join(QStringLiteral(" / ")));
                const QString expectedBody =
                    QStringLiteral("将删除这次为「%1」安装的 2 个文件。安装后被改动过的文件会保留。删除前会先备份这些文件。\n\n待撤销：\n%2")
                        .arg(inst, pickerLines.value(0));
                check(confirmBody == expectedBody,
                      "★★★ D2-4a 确认框正文为定稿句", confirmBody);
            }

            // (b) 超 12 字 title、1 个 added：截断到 12 字加「…」，不带「等 N 个文件」。
            {
                const QString inst = QStringLiteral("mw-d24a-long");
                QDir().mkpath(AppPaths::versionDir(inst));
                QString backupId, writeProblem;
                check(AgentBackups::writeResourceInstall(
                          inst, QStringLiteral("d24a-s2"), QString(),
                          QStringLiteral("ComplementaryReimagined"),
                          {QStringLiteral("shaderpacks/comp.zip")},
                          {{QStringLiteral("shaderpacks/comp.zip"), fakeSha1}},
                          &backupId, &writeProblem),
                      "D2-4a：写好超长 title 的 resources.install 备份", writeProblem);
                QStringList pickerLines, confirmButtons;
                QString confirmTitle, confirmBody;
                check(runPicker(inst, false, &pickerLines, &confirmTitle, &confirmBody, &confirmButtons),
                      "D2-4a：超长 title 备份打开选择框");
                const QRegularExpression truncRe(
                    QStringLiteral("^智能体安装：Complementar…（\\d{4}-\\d{2}-\\d{2} \\d{2}:\\d{2}）$"));
                check(pickerLines.size() == 1 && truncRe.match(pickerLines.constFirst()).hasMatch(),
                      "★★ D2-4a 资源名超 12 字截断加「…」，单文件格式正确",
                      pickerLines.join(QStringLiteral(" | ")));
            }

            // (c) title 为空：退成第一个文件名。
            {
                const QString inst = QStringLiteral("mw-d24a-notitle");
                QDir().mkpath(AppPaths::versionDir(inst));
                QString backupId, writeProblem;
                check(AgentBackups::writeResourceInstall(
                          inst, QStringLiteral("d24a-s3"), QString(), QString(),
                          {QStringLiteral("mods/iris.jar")},
                          {{QStringLiteral("mods/iris.jar"), fakeSha1}},
                          &backupId, &writeProblem),
                      "D2-4a：写好空 title 的 resources.install 备份", writeProblem);
                QStringList pickerLines, confirmButtons;
                QString confirmTitle, confirmBody;
                check(runPicker(inst, false, &pickerLines, &confirmTitle, &confirmBody, &confirmButtons),
                      "D2-4a：空 title 备份打开选择框");
                const QRegularExpression fallbackRe(
                    QStringLiteral("^智能体安装：iris\\.jar（\\d{4}-\\d{2}-\\d{2} \\d{2}:\\d{2}）$"));
                check(pickerLines.size() == 1 && fallbackRe.match(pickerLines.constFirst()).hasMatch(),
                      "★★★ D2-4a title 为空时退成第一个文件名",
                      pickerLines.join(QStringLiteral(" | ")));
            }
        }
        AppPaths::setMinecraftDir(originalGameRoot);
    }

    // #240 收尾：50 ms 合并窗口里攒着的那一口，三条收尾路径都不能丢。
    // 每条都是假模型先吐两口、再同步补一口，紧接着触发收尾——窗口还没到期。
    {
        const auto makeSession = [&](const QString &line) {
            AgentSession made;
            QString makeProblem;
            if (!controller->sessionStore()->create(&made, &makeProblem)) return QString();
            Agent::Message mine;
            mine.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            mine.role = Agent::Role::User;
            mine.content = line;
            mine.status = Agent::MessageStatus::Complete;
            mine.createdAt = QDateTime::currentDateTimeUtc();
            made.messages.append(mine);
            made.meta.title = line;
            if (!controller->sessionStore()->save(made, false, &makeProblem)) return QString();
            return made.meta.id;
        };
        const auto lastAssistantOf = [&](const QString &sessionId, Agent::Message *out,
                                         QString *problem) {
            AgentSession readBack;
            if (!controller->sessionStore()->load(sessionId, &readBack, problem)) return false;
            if (readBack.messages.isEmpty()) {
                *problem = QStringLiteral("会话里没有消息");
                return false;
            }
            *out = readBack.messages.constLast();
            return out->role == Agent::Role::Assistant;
        };
        const auto describe = [](const Agent::Message &message, const QString &problem) {
            return QStringLiteral("正文=%1 问题=%2").arg(message.content, problem);
        };
        // 假模型 `holdNext` 那一路先吐这两口，用例再同步补一口「最后一口。」。
        const QString expected = QStringLiteral("收到：启动日志结论最后一口。");

        // ① 报错：吐到一半失败，最后一口得进会话。
        {
            const QString id = makeSession(QStringLiteral("#240 收尾：途中报错"));
            check(!id.isEmpty(), "#240 收尾：造一条会话（报错用例）");
            controller->selectSessionForTest(id);
            fake.holdNext = true;
            controller->sendForTest(QStringLiteral("#240 收尾：路上断了"));
            check(waitFor([&] { return !controller->loop()->assistantMessage().content.isEmpty(); }),
                  "#240 收尾：假模型先吐了两口（报错用例）");
            // 同一段栈里补最后一口再报错：合并窗口还没到期，控制器手里留着这一口。
            fake.pushDeltas({QStringLiteral("最后一口。")});
            fake.failCurrent(QStringLiteral("假模型中途报错"));
            check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Failed; }),
                  "#240 收尾：报错用例以 Failed 收尾");
            Agent::Message stored;
            QString problem;
            check(lastAssistantOf(id, &stored, &problem) && stored.content == expected,
                  "#240 收尾：报错时窗口里攒着的那一口也进了会话", describe(stored, problem));
        }

        // ② 切会话：上一会话攒着最后一口，立刻切走。
        {
            const QString id = makeSession(QStringLiteral("#240 收尾：切走"));
            check(!id.isEmpty(), "#240 收尾：造一条会话（切会话用例）");
            controller->selectSessionForTest(id);
            fake.holdNext = true;
            controller->sendForTest(QStringLiteral("#240 收尾：切走看看"));
            check(waitFor([&] { return !controller->loop()->assistantMessage().content.isEmpty(); }),
                  "#240 收尾：假模型先吐了两口（切会话用例）");
            const QString other = makeSession(QStringLiteral("#240 收尾：切过去"));
            check(!other.isEmpty(), "#240 收尾：造第二条会话");
            fake.pushDeltas({QStringLiteral("最后一口。")});
            controller->selectSessionForTest(other);
            check(controller->currentSessionId() == other, "#240 收尾：切到了另一条会话");
            Agent::Message stored;
            QString problem;
            check(lastAssistantOf(id, &stored, &problem) && stored.content == expected,
                  "#240 收尾：切会话时攒着的那一口留在上一会话", describe(stored, problem));
        }

        // ③ 关窗：攒着最后一口时 shutdown，落盘的那份得是全的。
        {
            const QString id = makeSession(QStringLiteral("#240 收尾：关窗"));
            check(!id.isEmpty(), "#240 收尾：造一条会话（关窗用例）");
            controller->selectSessionForTest(id);
            fake.holdNext = true;
            controller->sendForTest(QStringLiteral("#240 收尾：关窗看看"));
            check(waitFor([&] { return !controller->loop()->assistantMessage().content.isEmpty(); }),
                  "#240 收尾：假模型先吐了两口（关窗用例）");
            fake.pushDeltas({QStringLiteral("最后一口。")});
            controller->shutdown();
            Agent::Message stored;
            QString problem;
            check(lastAssistantOf(id, &stored, &problem) && stored.content == expected,
                  "#240 收尾：关窗时攒着的那一口也落了盘", describe(stored, problem));
        }
    }

    // #10：启动后落在空白新对话（不多建会话文件）；只有最近那条还有没收尾的修复事务时才打开它。
    // 这件事只在控制器构造时做一次，所以另开窗口，让它真的走一遍启动流程。
    {
        AgentSessionStore sessions;
        AgentRepairState::Store states;
        const auto makeSession = [&](const QString &title, const QString &skill) {
            AgentSession made;
            QString problem;
            if (!sessions.create(&made, &problem)) return QString();
            Agent::Message line;
            line.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            line.role = Agent::Role::User;
            line.content = QStringLiteral("启动就崩，帮我看看");
            line.status = Agent::MessageStatus::Complete;
            line.createdAt = QDateTime::currentDateTimeUtc();
            made.messages.append(line);
            made.meta.title = title;
            made.meta.skill = skill;
            if (!sessions.save(made, false, &problem)) return QString();
            return made.meta.id;
        };
        const QString crashSession =
            makeSession(QStringLiteral("上次的崩溃急救"), QStringLiteral("crash-rescue"));
        check(!crashSession.isEmpty(), "#10 默认会话：先摆一条崩溃急救会话");
        QList<AgentSessionMeta> before;
        sessions.list(&before, nullptr);
        const int countBefore = before.size();
        {
            MainWindow probe;
            probe.show();
            QCoreApplication::processEvents();
            AgentController *fresh = probe.agentController();
            check(fresh != nullptr && fresh->currentSessionId().isEmpty(),
                  "#10 默认会话：启动后停在空白新对话",
                  fresh != nullptr ? fresh->currentSessionId() : QString());
            QList<AgentSessionMeta> after;
            sessions.list(&after, nullptr);
            QStringList appeared;
            for (const AgentSessionMeta &meta : after) {
                bool known = false;
                for (const AgentSessionMeta &older : before) {
                    if (older.id == meta.id) known = true;
                }
                if (!known) appeared << meta.title + QLatin1Char('/') + meta.skill;
            }
            check(after.size() == countBefore, "#10 默认会话：没有多建会话文件",
                  QString::number(after.size()) + QLatin1Char('/') + QString::number(countBefore) +
                      QStringLiteral(" 新出现的：") + appeared.join(QStringLiteral("、")));
        }

        // 最近那条挂着没收尾的修复事务：启动后直接打开它，玩家得找得到正在修的东西。
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        workspace.id = AgentWorkspaceStore::newId();
        workspace.sourceInstanceId = QStringLiteral("mw-default-session");
        workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
        workspace.rootPath = workspaces.workspaceRoot(workspace.id);
        workspace.status = QStringLiteral("ready");
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        record.id = AgentRepairTransactionStore::newId();
        record.instanceId = workspace.sourceInstanceId;
        record.workspaceId = workspace.id;
        record.state = QStringLiteral("prepared");
        record.sessionId = crashSession;
        AgentRepairState::State state = AgentRepairState::fresh(
            crashSession, workspace.sourceInstanceId, QStringLiteral("crash-rescue"));
        state.transactionId = record.id;
        QString transactionProblem;
        check(workspaces.create(workspace, &transactionProblem) &&
                  transactions.create(record, &transactionProblem) &&
                  states.save(crashSession, state, &transactionProblem),
              "#10 默认会话：给最近那条挂一个没收尾的修复事务", transactionProblem);
        {
            MainWindow probe;
            probe.show();
            QCoreApplication::processEvents();
            AgentController *fresh = probe.agentController();
            check(fresh != nullptr && fresh->currentSessionId() == crashSession,
                  "#10 默认会话：有活动事务时打开它",
                  fresh != nullptr ? fresh->currentSessionId() : QString());
        }

        // 收尾：事务收掉、会话删掉，别影响后面的用例。
        transactions.updateState(record.id, QStringLiteral("rolled_back"), QString(), nullptr);
        workspaces.remove(workspace.id, true, nullptr);
        const QStringList created{crashSession};
        for (const QString &id : created) {
            QString deleteProblem;
            if (sessions.requestDeletion(id, &deleteProblem)) {
                sessions.completeDeletion(id, &deleteProblem, nullptr);
            }
            states.remove(id, nullptr);
        }
    }

    // ---------- #389：附件预检、落盘与删除 ----------
    {
        if (OverlayHost *open = currentOverlay()) open->closeOverlay();
        controller->setStrictEgressForTest(false);
        QImage sample(320, 240, QImage::Format_RGB32);
        sample.fill(QColor(30, 140, 90));
        AgentView::PendingAttachment image;
        image.name = QStringLiteral("截图.png");
        image.image = sample;

        AgentProviderProfile blocked = profile;
        blocked.imageInput = QStringLiteral("no");
        controller->applyProfileForTest(blocked, secret);
        page->composer()->setPlainText(QStringLiteral("带图的一句"));
        const int blockedStarts = fake.starts;
        PromptAnswerer blockedAnswerer({0});
        blockedAnswerer.start();
        controller->sendForTest(QStringLiteral("带图的一句"), {image});
        blockedAnswerer.stop();
        check(fake.starts == blockedStarts && blockedAnswerer.answered.size() == 1 &&
                  blockedAnswerer.answered.constFirst().title == QStringLiteral("附件不能发送"),
              "#389 附件：模型不支持图片时拦下并弹窗",
              QString::number(blockedAnswerer.answered.size()));
        check(page->composer()->toPlainText() == QStringLiteral("带图的一句"),
              "#389 附件：拦下后输入框内容还在");

        AgentProviderProfile allowed = profile;
        allowed.imageInput = QStringLiteral("yes");
        allowed.deployment = QStringLiteral("local");
        allowed.baseUrl = QStringLiteral("http://127.0.0.1:11434/v1");
        controller->applyProfileForTest(allowed, secret);
        const int allowStarts = fake.starts;
        controller->sendForTest(QStringLiteral("看这张图"), {image});
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }) &&
                  fake.starts == allowStarts + 1,
              "#389 附件：本地部署 + 声明支持时发出请求", QString::number(fake.starts));
        {
            const QJsonArray built = AgentProviderAdapters::buildMessages(
                allowed, fake.lastRequest.messages, fake.lastRequest.systemPrompt);
            QJsonObject userJson;
            for (const QJsonValue &value : built) {
                const QJsonObject object = value.toObject();
                if (object.value(QStringLiteral("role")).toString() == QStringLiteral("user")) {
                    userJson = object;
                }
            }
            const QJsonArray content = userJson.value(QStringLiteral("content")).toArray();
            check(content.size() == 2 &&
                      content.at(0).toObject().value(QStringLiteral("type")) ==
                          QLatin1String("text") &&
                      content.at(1).toObject().value(QStringLiteral("image_url")).toObject()
                              .value(QStringLiteral("url")).toString()
                              .startsWith(QStringLiteral("data:image/")),
                  "#389 附件：图片以 content-parts 发出");
        }
        const QString imageSession = controller->currentSessionId();
        const QString attachmentDir = AgentPaths::attachmentDir(imageSession);
        check(QDir(attachmentDir).entryList(QDir::Files).size() == 1,
              "#389 附件：发送后落盘一份",
              QDir(attachmentDir).entryList(QDir::Files).join(QLatin1Char(',')));

        AgentView::PendingAttachment text;
        text.name = QStringLiteral("pasted-text-1.txt");
        text.text = QString(AgentComposer::pasteAttachmentChars(), QLatin1Char('c'));
        page->composer()->clear();
        const int textStarts = fake.starts;
        controller->sendForTest(QString(), {text});
        check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }) &&
                  fake.starts == textStarts + 1,
              "#389 附件：只带附件也能发出", QString::number(fake.starts));
        {
            const QJsonArray built = AgentProviderAdapters::buildMessages(
                allowed, fake.lastRequest.messages, fake.lastRequest.systemPrompt);
            QJsonObject userJson;
            for (const QJsonValue &value : built) {
                const QJsonObject object = value.toObject();
                if (object.value(QStringLiteral("role")).toString() == QStringLiteral("user")) {
                    userJson = object;
                }
            }
            const QJsonValue content = userJson.value(QStringLiteral("content"));
            check(content.isString() &&
                      content.toString().contains(QStringLiteral("[Attached file: pasted-text-1.txt")) &&
                      content.toString().contains(QStringLiteral("ccc")),
                  "#389 附件：只带文本附件时 content 仍是字符串");
        }

        check(controller->deleteSessionForTest(imageSession) && !QDir(attachmentDir).exists(),
              "#389 附件：删会话后附件目录没了");

        // 「自动」档：先向接口实测这个模型收不收图片，实测回来才决定发不发（#389）。
        // 内置目录的标记不参与判定 —— deepseek-flash 就是被旧标记拦错的。
        AgentProviderProfile automatic = profile;
        automatic.imageInput = QStringLiteral("auto");
        automatic.deployment = QStringLiteral("local");
        automatic.baseUrl = QStringLiteral("http://127.0.0.1:11434/v1");
        controller->applyProfileForTest(automatic, secret);
        const int autoStarts = fake.starts;
        const int probesBefore = fake.probeRequests.size();
        controller->sendForTest(QStringLiteral("自动判定的一句"), {image});
        check(fake.starts == autoStarts && fake.probeRequests.size() == probesBefore + 1 &&
                  fake.probeRequests.constLast().model == automatic.model,
              "#389 附件：自动档先实测，不直接发也不直接拦",
              QString::number(fake.probeRequests.size() - probesBefore));
        {
            PromptAnswerer refused({0});
            refused.start();
            emit fake.imageSupportProbed(fake.probeRequests.constLast().requestId, true, false,
                                         QStringLiteral("该模型不收图片"));
            refused.stop();
            check(fake.starts == autoStarts && refused.answered.size() == 1 &&
                      refused.answered.constFirst().title == QStringLiteral("附件不能发送"),
                  "#389 附件：实测说不收图片就拦下并弹窗",
                  QString::number(refused.answered.size()));
        }
        {
            // 结论记下来了：同一个模型再发带图的消息不重复实测，直接按结论拦。
            const int probesNow = fake.probeRequests.size();
            PromptAnswerer again({0});
            again.start();
            controller->sendForTest(QStringLiteral("再来一次"), {image});
            again.stop();
            check(fake.probeRequests.size() == probesNow && fake.starts == autoStarts,
                  "#389 附件：已有结论时不再重复实测",
                  QString::number(fake.probeRequests.size() - probesNow));
        }
        {
            // 换一个模型：重新实测；这次说支持 → 真发出去。
            AgentProviderProfile supported = automatic;
            supported.model = QStringLiteral("fake-model-vision");
            controller->applyProfileForTest(supported, secret);
            const int probesNow = fake.probeRequests.size();
            controller->sendForTest(QStringLiteral("看这张图"), {image});
            check(fake.probeRequests.size() == probesNow + 1 && fake.starts == autoStarts,
                  "#389 附件：换模型后重新实测",
                  QString::number(fake.probeRequests.size() - probesNow));
            emit fake.imageSupportProbed(fake.probeRequests.constLast().requestId, true, true,
                                         QString());
            check(waitFor([&] { return controller->loop()->state() == AgentLoop::State::Completed; }) &&
                      fake.starts == autoStarts + 1,
                  "#389 附件：实测说支持就发出去", QString::number(fake.starts - autoStarts));
        }
        {
            // 实测没测出结论（认证失败 / 限流 / 网络）：拦下并写清原因，附件留在输入框。
            AgentProviderProfile unknown = automatic;
            unknown.model = QStringLiteral("fake-model-unknown");
            controller->applyProfileForTest(unknown, secret);
            const int probesNow = fake.probeRequests.size();
            const int unknownStarts = fake.starts;
            PromptAnswerer failed({0});
            failed.start();
            controller->sendForTest(QStringLiteral("没测出来的一句"), {image});
            if (fake.probeRequests.size() == probesNow + 1) {
                emit fake.imageSupportProbed(fake.probeRequests.constLast().requestId, false, false,
                                             QStringLiteral("接口返回 401：密钥无效或无权访问。"));
            }
            failed.stop();
            check(fake.starts == unknownStarts && failed.answered.size() == 1 &&
                      failed.answered.constFirst().text.contains(QStringLiteral("401")),
                  "#389 附件：实测没结论时拦下并写清原因",
                  QString::number(failed.answered.size()));
        }
        controller->applyProfileForTest(profile, secret);
    }

    check(controller->loop()->state() == AgentLoop::State::Cancelled ||
              !controller->loop()->busy(),
          "真窗口：shutdown 后不再 busy");
    check(startupNetwork.hits.value(QStringLiteral("/version_manifest_v2.json")) > 0,
          "#521 窗口启动时从本机模拟服务获取版本列表");
    return 0;
}
