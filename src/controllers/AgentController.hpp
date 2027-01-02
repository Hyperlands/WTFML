/**
 * @file AgentController.hpp
 * @brief 智能体 UI 与核心层的唯一接线点：会话、API 配置、流式聊天、停止/重试、加密、实例关联、导出。
 *
 * 文件工具只作用于本会话锁定的实例（Stage 1B，写入逐次确认）；不启动 MCP。所有网络只走 `AgentModelClient`；
 * 所有凭据只走 `AgentSecretStore`；所有会话落盘只走 `AgentSessionStore`。
 */

#pragma once

#include "agent/AgentArtifactStore.hpp"
#include "agent/AgentAttachmentPolicy.hpp"
#include "agent/AgentAttachmentStore.hpp"
#include "agent/AgentBackupIndex.hpp"
#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentExecutionController.hpp"
#include "agent/AgentRepairState.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentFileToolEngine.hpp"
#include "agent/AgentLauncherHost.hpp"
#include "agent/AgentLauncherTools.hpp"
#include "agent/AgentMcpToolEngine.hpp"
#include "agent/AgentWorkflow.hpp"
#include "agent/AgentWorkflowEngine.hpp"
#include "agent/AgentCommandTools.hpp"
#include "agent/AgentWebTools.hpp"
#include "agent/McpManager.hpp"
#include "agent/McpTrustStore.hpp"
#include "agent/QtAgentWebTransport.hpp"
#include "agent/AgentFileTools.hpp"
#include "agent/AgentInstanceLock.hpp"
#include "agent/AgentLoop.hpp"
#include "agent/AgentSessionStore.hpp"
#include "agent/AgentSessionStateBlock.hpp"
#include "agent/AgentSettings.hpp"
#include "agent/AgentTypes.hpp"
#include "controllers/AgentTaskLedger.hpp"

#include "AgentProviderCatalog.hpp"
#include "AgentViewTypes.hpp"

#include <QHash>
#include <QImage>
#include <QJsonObject>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

class AgentMcpPage;
class AgentWebPictures;
class AgentLaunchHost;
class AgentTestLaunchToolEngine;
class AgentRepairToolEngine;
class AgentModToolEngine;
class AgentPlayHost;
class AgentPlayToolEngine;
class AgentGameHost;
class AgentGameToolEngine;
class AgentPerfToolEngine;
class AgentJfrToolEngine;
class AgentSkillToolEngine;
class AgentOperationReportTools;
class AgentPage;
class AgentSettingsPage;
class AgentModelClient;
class OverlayHost;
class QTimer;

class AgentController : public QObject {
    Q_OBJECT

public:
    AgentController(AgentPage *page, OverlayHost *overlay, QObject *parent = nullptr);
    ~AgentController() override;

    /// 关窗/析构：取消在飞请求、停节流保存、把会话刷盘。必须有界。
    void shutdown();

    AgentPage *page() const { return m_page; }
    AgentSessionStore *sessionStore() { return &m_store; }
    AgentLoop *loop() { return m_loop; }
    /// #130：智能体操作记进任务中心。任务中心晚于本控制器建，由 MainWindow 事后接上。
    void setTaskManager(Tasks::TaskManager *tasks) { m_taskLedger->setTaskManager(tasks); }
    AgentTaskLedger *taskLedger() { return m_taskLedger; }
    bool ownsTask(Tasks::TaskId id) const { return m_taskLedger->owns(id); }
    bool canCancelTask(Tasks::TaskId id) const { return m_taskLedger->canCancel(id); }
    /// 任务中心「取消」：收掉这一项并停下当前回复；计划任务另把工作流标为失败。
    bool cancelTask(Tasks::TaskId id);
    /// 「查看会话」在会话已删除时提示。「转到智能体」传 false，找不到会话时只切页。
    bool openTaskSession(Tasks::TaskId id, bool notifyMissing = true);
    AgentFileToolEngine *toolEngine() { return m_toolEngine; }
    AgentCompositeToolEngine *compositeEngine() { return m_compositeEngine; }
    AgentWorkflow *workflow() { return &m_workflow; }
    McpManager *mcpManager() { return m_mcpManager; }
    /// 打开 MCP 服务器页（API 设置里的「MCP 服务器…」和测试入口都走它）。
    void openMcpSettings();
    /// 「搜索服务」页的各家（界面不依赖 `src/`，由这里转成界面类型），带上是否配好、最近一次失败。
    QList<AgentView::WebSearchService> webSearchServices() const;
    /// 在智能体设置页里进「搜索服务」；返回时回到设置页，没保存的改动还在。
    void openWebSearchSettings();
    /// 主窗口建好的启动器能力宿主（不转移所有权）。没有宿主时启动器工具一律拒绝。
    void setLauncherHost(AgentLauncherHost *host);
    /// 主窗口建好的「启动游戏」宿主（不转移所有权）。没接上时 play.* 一律报错。
    void setPlayHost(AgentPlayHost *host);
    /// 主窗口建好的游戏内提问宿主（不转移所有权）。没接上时 game.* 一律报「宿主未接入」。
    void setGameHost(AgentGameHost *host);

    /// 主窗口提供“当前主页选中的实例 + 游戏根身份”；首次实例工具调用时锁定。
    using InstanceProvider = std::function<AgentInstanceInfo()>;
    void setInstanceContextProvider(InstanceProvider provider);
    /// 当前游戏目录下的全部实例（「实例」下拉的选项；锁定的实例是否还在也按它判）。
    using InstanceListProvider = std::function<QList<AgentInstanceInfo>()>;
    void setInstanceListProvider(InstanceListProvider provider);
    void setServerListProvider(InstanceListProvider provider) { m_serverListProvider = std::move(provider); }
    /// 删除新建实例的回调（#317 E5：必须走启动器现有删除实例流程，含确认框）。
    using DeleteInstanceHandler = std::function<bool(const QString &instanceId)>;
    void setDeleteInstanceHandler(DeleteInstanceHandler handler);

    /// 测试专用：固定实例根目录与实例信息，不经过主页。
    void setInstanceContextForTest(const QString &rootPath, const AgentInstanceInfo &info);
    /// 测试专用：走审批卡
    void approveToolForTest(bool approved);
    /// 测试专用：取消在飞请求后直接删除当前会话（跳过确认弹层）。
    bool deleteSessionForTest(const QString &sessionId);

    /// 测试专用：换掉真实网络客户端（不转移所有权；调用方负责活得比控制器久）。
    void setModelClientForTest(AgentModelClient *client);
    /// 崩溃卡片上的「使用智能体询问」：另起一条会话、锁住崩的那个实例，把崩溃摘要带进去
    /// 直接开工。客户端附上 crash-rescue 和 repair-plan，服务端走日志和崩溃快照诊断。
    /// 没配置模型时走正常的设置页提示，不在这里偷偷替用户配一个。
    /// @param instanceId 崩溃实例的目录名。未知时拒绝自动交接。
    /// @param crashKey 此次崩溃的去重键（可为空）。
    /// @param serverRootId 服务端事发时的游戏目录标识。客户端传空。
    bool askAboutCrash(const QString &context, const QString &instanceId = QString(),
                       const QString &crashKey = QString(), const QString &serverRootId = {});

    /// 「使用智能体询问」二级弹窗里那一行：一条能续接的对话。
    struct HandoffConversation {
        QString id;
        QString title;         ///< 对话标题（没起名的写「新对话」）。
        QString instanceName;  ///< 绑定的实例名；空串 = 没绑实例。
    };
    /// 能续接的对话（和左侧会话列表同一套过滤与排序：置顶在前、其余按最近更新）。
    /// 绑定服务端的那几条不列 —— 这一颗问的是客户端实例的崩溃，交给服务端对话只会锁错对象。
    QList<HandoffConversation> handoffConversations(const QString &instanceId);
    /// 把这次崩溃交给**用户挑的那条已有对话**：切过去、记一次新的崩溃处置、附上崩溃急救与
    /// 修复计划手册并直接开工。@p sessionId 为空 = 走 `askAboutCrash()` 那条默认路径。
    /// 对话必须未绑定或已绑定到相同目录下的同一实例。
    bool askAboutCrashInSession(const QString &sessionId, const QString &context,
                                const QString &instanceId = QString(),
                                const QString &crashKey = QString());

    /// 文件缺失提示上的「询问智能体」：另起一条会话、锁住出问题的实例，把**全部**缺失文件
    /// 信息（`MissingFilesContext::build()` 拼的那一份，一条都不截断）带进去直接开工；
    /// 首条用户消息附上 mod-maintenance + upgrade + repair-plan。
    /// 没配置模型时走正常的设置页提示，不在这里偷偷替用户配一个。
    /// @param instanceId 出问题的实例（可为空：空则按主页当前实例、第一次实例工具调用时锁定）。
    bool askAboutMissingFiles(const QString &context, const QString &instanceId = QString());

    /// 实例升级失败提示上的「询问智能体」：锁定实例，带上升级阶段和失败原因开工。
    bool askAboutUpgradeFailure(const QString &context, const QString &instanceId = QString());

    /// 测试专用：不经过设置页直接摆一份可用的 profile/key。
    void applyProfileForTest(const AgentProviderProfile &profile, const QString &apiKey);
    void cancelForTest() { onStop(); }
    void sendForTest(const QString &text) { onSend(text, {}); }
    /// 测试专用：带附件发送（等价于输入框里摆了几份附件再点发送）。
    void sendForTest(const QString &text, const QList<AgentView::PendingAttachment> &attachments) {
        onSend(text, attachments);
    }
    /// 测试专用：直接切会话（等价于点列表里那一行），不走界面、不经过事件循环。
    void selectSessionForTest(const QString &sessionId) { selectSession(sessionId); }
    /// 测试专用：模拟一次崩溃处置（崩溃卡片转发 / 回合内发现崩溃）：新开一次处置、记下
    /// crashKey，并把 crash-rescue + repair-plan 排进下一条用户消息（#317 E3）。
    void beginCrashIncidentForTest(const QString &crashKey);
    /// 测试专用：直接选实例（等价于点实例下拉里的一项），跳过不了那个三岔口确认框。
    void chooseInstanceForTest(const QString &instanceId) { onInstanceChosen(instanceId); }
    /// 测试专用：工作流此刻的阶段、计划步数与批准状态（`AgentWorkflow::statusJson()`）。
    QJsonObject workflowStatusForTest() const { return m_workflow.statusJson(); }
    /// 全局权限档（#317：ask / auto / full，缺省 auto）。
    AgentPermissionMode permissionMode() const { return m_permissionMode; }
    void setPermissionMode(AgentPermissionMode mode);
    /// 严格外发开关（设置页那颗勾）：改了之后同步所有引擎，并重算挂起的审批卡。
    void applyStrictEgress(bool strict);
    /// 测试专用：把严格外发设成 @p strict（与设置页保存走同一条路）。
    void setStrictEgressForTest(bool strict) { applyStrictEgress(strict); }
    /// 测试专用：注入一条完全访问自动执行记录，走与真实工具相同的入会话与画卡路径。
    void recordAutoExecutedForTest(const AgentApprovalPolicy::AutoExecutedRecord &record);

    /// 测试专用：Auto-safe 授权器里此刻绑定的事务与工作区。
    QPair<QString, QString> autoSafeTransactionForTest() const {
        return {m_autoSafe.transactionId(), m_autoSafe.workspaceId()};
    }
    /// 测试专用：Auto-safe 授权器是不是开着（页面那颗胶囊是同一份状态的投影）。
    bool autoSafeEnabledForTest() const { return m_autoSafe.enabled(); }
    /// 测试专用：授权绑在哪个会话上（没有会话时打开的那份为空，`onSend` 补建会话后变成新会话）。
    QString autoSafeSessionForTest() const { return m_autoSafe.sessionId(); }
    QString currentSessionId() const { return m_session.meta.id; }
    /// 测试专用：当前内存里的处置状态（incidentId / crashKey / skill / stage 等）。
    AgentRepairState::State repairStateForTest() const {
        return m_execution != nullptr ? m_execution->repairState() : AgentRepairState::State{};
    }

    /// API 配好没有（`refreshApiState()` 算的那一份）。HUD 据此在本地实例搜索和智能体输入之间切换。
    bool isConfigured() const { return m_configured; }
    /// 模型接口现在能不能用：空串 = 可用，非空 = 原因（没选模型、地址不合法、没有 API Key）。
    /// 与发送前那道闸是同一个判据；启动游戏时据此决定带不带游戏内提问的模组。
    QString configurationProblem() const;
    /// 打开 API 设置（测试与验收脚本直接用）。就是 `openSettings()`，覆盖层被占着时它自己会让位后排到下一轮。
    void openSettingsFromHud() { openSettings(); }

    // ---------- HUD：输入框交给智能体（#317 E6：跟随智能体页当前打开的会话） ----------
    /// HUD 输入框提交：直接续接当前会话（无会话或当前会话不可用时先建一条空会话），然后走现有的 `onSend()`。
    /// 每条消息带 Surface 提示，首条附 play skill（#317 E3）。
    void sendFromHud(const QString &text);
    /// HUD 的确认卡：批准/拒绝走同一个审批状态机（`onApproval()`）。
    void approveFromHud(bool approved) { onApproval(approved); }
    /// HUD 的「本会话允许」：和主界面智能体页同一条路（`onSessionApproval()`）。
    void approveSessionFromHud() { onSessionApproval(); }
    /// HUD 的「停止」：和智能体页的停止同一条路（`onStop()`）。
    void stopFromHud() { onStop(); }

    // ---------- 游戏内提问（#204）：模组把问题发上来 ----------
    /// 玩家在游戏里问的一句。每个游戏会话第一次提问时新建一条对话并锁到这个实例
    /// （@p instanceId，由调用方从运行中的那份游戏会话取），同一次游戏后面的提问接着用它；
    /// 玩家中途在启动器里切去别的对话时切回来再发，那条已不可用（归档、损坏、加密未解锁）
    /// 就另起一条。@p context（游戏报的版本、加载器、维度、手持物品，界面加的正在看的那一步）写进这条用户消息的
    /// `modelContext`，并自动附上 `in-game` 手册。
    /// @param gameSessionKey 游戏会话键（`GameBridge::sessionKey()`）。
    /// @return 空串 = 这一句已交给模型；非空 = 没能发出去的原因（给游戏聊天栏显示），
    ///         此时不建会话、不发消息、不打开设置页。
    QString sendFromGame(const QString &gameSessionKey, const QString &instanceId,
                         const QString &text, const QJsonObject &context);
    /// 游戏会话结束：忘掉「哪次游戏用哪条对话」的对应关系（对话本身留着）。会话账上那一栏不清 ——
    /// 游戏结束时那条记录自己也跟着没了（见 LauncherManager 的会话账）。
    void forgetGameSession(const QString &gameSessionKey);
    /// 接回来的一局（重开启动器后 `LauncherManager` 接回来的那份）：把当初用的那条对话 id 装回
    /// 「这一局用哪条对话」的对应关系里（主窗口从会话账的 `agentConversation` 一栏读出来交给这里）。
    /// 那条对话已经删了、归档了、打不开时不用在这里判：下一次 `sendFromGame()` 自己另起一条。
    /// 这个 id 本来就是账上读出来的，所以这里不再发 `gameSessionMapped`。
    void rememberGameSession(const QString &gameSessionKey, const QString &conversationId);
    /// 这一局现在记着用哪条对话（验证工程读它）。没有对应关系时是空串。
    QString gameConversationForTest(const QString &gameSessionKey) const {
        return m_gameSessions.value(gameSessionKey);
    }
    /// 游戏卡片上的一张教程图片（#204）：编号是模型写出的 6 位十六进制，挑图时已登记。回调保证调一次，
    /// 失败时给空图。走一条独立的网络传输：取消一轮提问会对联网工具那条调 `abortAll()`，不会把它掐掉。
    void loadWebPicture(const QString &id,
                        std::function<void(const QImage &image, const QString &site)> done);
    /// 测试专用：卡片图片走的那条网络传输与联网工具那条（确认不是同一条，取消一轮提问不会掐掉取图）。
    QtAgentWebTransport *pictureTransportForTest() const { return m_pictureTransport; }
    QtAgentWebTransport *webTransportForTest() const { return m_webTransport; }

    // ---------- 装完之后（HUD 修复单 B） ----------
    /// 装完就启动那一段的结果写进对话（#1）：本地助手消息，落盘，下一轮随历史发给模型。
    /// @param sessionId 被盯的安装所属的会话（`PlayAfterInstall::watch()` 时记下来的）；
    ///        不是当前这条会话时只改盘上那一份，不动屏上这一段。
    void notePlayOutcome(const QString &sessionId, const QString &text);
    /// 主页选中的实例换了（#11）：胶囊跟着换。会话锁了实例时显示的还是锁定的那个，不受影响。
    void homeInstanceChanged();

signals:
    /// 每次 `refreshApiState()` 算完都发（值可能没变）。
    void configuredChanged(bool configured);
    /// 全局权限档变更（逐项确认 / 自动审批 / 完全访问）。
    void permissionModeChanged(AgentPermissionMode mode);
    /// 完全访问档自动执行一条操作后发出，供界面画「已自动执行」卡并带还原入口。
    void autoExecuted(const AgentApprovalPolicy::AutoExecutedRecord &record);

    // ---------- HUD 的输出（无条件发出，HUD 不可见时只记状态；#317 E6） ----------
    void hudMessage(AgentView::Message message);
    /// 一行工具状态（「正在查看实例…」）；结束时发空串，表示这一行收起。
    /// @p mutating 为真表示该工具的风险不是 ReadOnly / NetworkRead（含 ExternalMcp）。
    /// @p spelledOut：这句写清了在做什么（正在搜索「…」），HUD 要写出来，不只放进悬停提示。
    void hudToolStatus(const QString &text, bool mutating = false, bool spelledOut = false);
    void hudApproval(const QJsonObject &request);
    void hudApprovalHidden();
    void hudStreaming(bool streaming);
    /// 这一句没能发出去（提示词不可用、线路没配好）：HUD 收尾成失败，原因就是这句话。
    void hudFailed(const QString &reason);
    /// 一行提示（停止后「已停止生成，已保留收到的部分。」、不可用会话回退「已新建会话。」等）。
    void hudNotice(const QString &text);
    /// 智能体页切换会话、新建对话或删空会话时发出：通知 HUD 清空浮层，不回放旧消息。
    void hudConversationReset();
    /// 游戏里问的一句这就要发给模型了：从这一发起，后面的 hud* 信号都属于这次游戏
    /// （@p gameSessionKey），直到启动器里另发了一句。没能发出去的不发这个信号。
    void gameTurnStarting(const QString &gameSessionKey);
    /// 这一局换了用的对话（`sendFromGame()` 新起一条时发）。主窗口据此把它记进会话账
    /// （`LauncherManager::rememberAgentConversation()`），重开启动器后接着用同一条对话。
    /// 一次游戏里可能换几次（那条对话不可用时另起一条），每次换都发。
    /// NOTE: 从账上把 id 装回来的那条路（`rememberGameSession()`）**不发**这个信号 ——
    /// 那只是把同一个值原样再写一遍盘。
    void gameSessionMapped(const QString &gameSessionKey, const QString &conversationId);
    /// 设置页把「游戏内提问」由关改开并保存了：主窗口当场在后台取一次模组清单（步 148）。
    void bridgeModRequested();

public slots:
    /// 切到别的选项卡时调用（#317 E6：不再打断进行中的回合）。
    void onPageHidden();
    /// 切回智能体页：「跟随主页」的胶囊按主页此刻的实例重算（主页实例可能在别的页换过）。
    void onPageShown();

private:
    void wirePage();
    void loadInitialSession();
    void refreshSessions();
    void selectSession(const QString &sessionId);
    void openSession(const QString &sessionId, bool resetHud);
    bool isCurrentSessionUsable();
    void discardBlankCurrent(const QString &nextId);
    void updateHeader();
    void refreshApiState();
    void scheduleSave();
    void flushSave(bool snapshot);
    void upsertAssistant(const Agent::Message &message);
    /// 流式增量的合并窗口（#240）：切会话、关窗、回合结束、回合失败时都要先刷出。
    void flushAssistantUpdate();
    void scheduleAssistantFlush();
    // 下面五个：界面那一份调用 + HUD 那一发信号，一处发完。
    void upsertPageMessage(const AgentView::Message &message);
    void upsertPageToolCard(const AgentView::ToolCard &card);
    /// 重算 @p callId 所在那一轮的联网卡；不是联网调用、或会话里找不到它时返回 false。
    bool refreshWebCard(const QString &callId, const QString &toolName);
    QString m_webCallId;  ///< 还没有结果的那次联网：审批卡出现、放行时靠它更新那句话
    void showPageApproval(const QJsonObject &request);
    void hidePageApproval();
    void setPageStreaming(bool streaming);
    void removeTrailingFailedAssistant();
    QString currentApiKey() const;
    void openSettings();
    void onSettingsSave();
    /// 「搜索服务」页的改动当场存；没存成的原因写回那一行。
    void onWebServicesChanged(const QStringList &serviceIds);
    void onWebKeySubmitted(const QString &serviceId, const QString &key);
    void onWebEndpointSubmitted(const QString &endpoint);
    void refreshWebSearchSummary();
    void onSettingsTest();
    /// 「拉取模型列表」：拿当前填的地址与 key 走 `GET /models`，结果回填设置页的模型下拉。
    void onSettingsModelsRequested();
    /// 设置页里选中的模型换了：去接口实测这个模型收不收图片，把结论写回「图片输入」下面那行说明。
    void onSettingsImageProbeRequested();
    void onSettingsDeleteProfile();
    bool onNewSession();
    /// 切到一条没内容的会话（当前这条空着就继续用它）；在飞请求先停、内容保留。
    bool ensureBlankSession(bool resetHud = true);
    /// 输入框上方的「对话已较长」提示：本会话压缩过，或上一次请求达到预算的 70%。
    void updateLongConversationHint();
    /// 转发入口（崩溃卡片 / 文件缺失提示）共用的那一步：把目标锁成会话实例
    /// （不在当前游戏目录就不锁，留给首次实例工具调用）。
    bool lockInstanceForHandoff(const AgentInstanceInfo &target);
    bool forwardCrash(const QString &context, const QString &instanceId, const QString &crashKey,
                      const QString &serverRootId, const QString &chosenSession);
    /// 转发入口共用的实例标签（清单里找不到名字时退回 id / 「锁定的实例」）。
    QString instanceLabel(const QString &instanceId) const;
    /// 转发正文：超过输入预算的四分之一时整份落成模型可读 artifact，用户消息里只留摘要与 id
    /// （模型用 `artifact.read` 分页读）；存不成照原样发，一条都不丢。
    QString handoffContext(const QString &context);
    /// 按当前权限档同步 Auto-safe 授权器：auto/full 常开并绑定当前会话与实例，ask 关闭。
    void syncAutoSafeForPermissionMode();
    /// 把当前会话与锁定实例告诉复合引擎。
    void syncAutoSafeContext();
    void onSend(const QString &text, const QList<AgentView::PendingAttachment> &attachments);
    /// 图片能力已有结论（或不需要图片）之后接着发：预检、建会话、落盘、起回合。
    void proceedSend(const QString &trimmed, const QList<EncodedAttachment> &encoded, bool fromHud,
                     bool fromGame, const QStringList &attachSkills, const QString &gameContext);
    /// 这批附件里有没有图片、且图片输入是「自动」且还没结论 —— 那样发送前要先向接口实测一次。
    bool needsImageProbe(const QList<EncodedAttachment> &encoded) const;
    /// 实测没测出结论时的那张弹窗：附件留在输入框，说明原因与出路。
    void showImageProbeBlocked(const QString &reason) const;
    void onStop();
    void onRetry(const QString &messageId);
    /// 流中断后点「继续」：已收到的正文留在历史里当断点，再发一轮要模型接着写。
    void onContinue(const QString &messageId);
    /// 轮次收尾时把「还开着事务」落盘：恢复说明留给下一条消息，会话列表标「未收尾」。
    void noteUnfinishedIncident();
    void onRename(const QString &sessionId, const QString &title);
    void onPin(const QString &sessionId, bool pinned);
    void onDelete(const QString &sessionId);
    void onEncryptToggled(bool encrypted);
    void onStorageHistoryRequested();
    void onInstanceMenuRequested();
    void onInstanceSummaryRequested();
    void onInstanceChosen(const QString &instanceId);
    void onExport(const QString &sessionId);
    AgentInstanceInfo homeInstance() const;
    QList<AgentInstanceInfo> instances() const;
    AgentInstanceInfo lockedInstance() const;
    QString lockedClientId() const;
    AgentInstanceInfo findInstance(const QString &id, bool server) const;
    void onApproval(bool approved);
    void onSessionApproval();
    /// 审批的最后一个闸门：把卡收掉、记账、把结果交回循环。
    /// `onApproval()` 在写权限不够时会先把权限拿到手再调这里。
    void commitApproval(bool approved);
    /// 这次审批要写的目录是不是游戏目录那一层（`versions/`、共享的 `libraries/`、`assets/`）。
    /// 空串 = 这次审批不需要写游戏目录，不做权限预检。
    QString elevationRootForApproval(const QJsonObject &request) const;
    /// 确保 @p root 写得进去；写不进去就弹一张说明卡，用户点「授予」后再向 Windows 要一次
    /// 管理员确认，授权落到文件夹 ACL 上（永久有效）。@p done 在拿到权限 / 用户放弃后回调。
    void ensureGameRootWritable(const QString &root, std::function<void(bool)> done);
    /// 已经在后台线程里跑的那次授权回来之后接着做的事（见 `ensureGameRootWritable()`）。
    void continueAfterElevation(bool granted, const QString &problem);
    /// 授权到手、上一轮也收尾了：把「可以重试了」那句话发出去（`完全访问` 档自动执行时没有卡可放行）。
    void flushElevationRetry();
    /// 权限档 / 严格外发变了之后重算挂起的那张审批卡：新档位允许就直接放行。
    /// @return true = 已自动放行。
    bool resolvePendingApprovalIfAllowed(const QString &trigger);
    void refreshPermissionModeUi();
    void recordAutoExecuted(const AgentApprovalPolicy::AutoExecutedRecord &record);
    void onAutoExecutedUndo(const QString &recordId);
    QList<AgentView::AutoExecutedCard> autoExecutedCardsFromSession() const;
    void refreshMcpPage();
    void onMcpConnect(const QString &serverId);
    void onMcpDisconnect(const QString &serverId);
    void onMcpAdd();
    void onMcpEdit(const QString &serverId);
    void onMcpRemove(const QString &serverId);
    /// 起服务器前的那一次确认：确认了就写确认记录并启动。
    bool confirmAndStart(const QString &serverId, bool reconnect);
    AgentView::McpServerDraft draftFrom(const McpServerConfig &server) const;
    McpServerConfig serverFrom(const AgentView::McpServerDraft &draft) const;
    void stopMcpServers();
    /// 把当前会话的系统提示与工具闸同步给 Loop（换会话、发消息前都走它）。
    void applySkillToLoop();
    /// 待发附件 → 编码结果（图片重编码、文本脱敏）。
    QList<EncodedAttachment> encodePending(const QList<AgentView::PendingAttachment> &attachments) const;
    /// 附件预检拦住时的那张弹窗（#389）：列原因，不发请求、不清输入框与待发附件。
    /// @param itemCount 这一轮编码出来的附件数：预检里有一条全局原因（数量 / 合计 / 配额 /
    ///        模型能力）时整批都发不出去，弹窗里的个数按它算，不按原因条数算。
    void showAttachmentsBlocked(const AgentAttachmentPolicy::Result &result, int itemCount) const;
    /// 图片外发确认（云端首次 / 严格模式）；确认后由控制器把「不再提示」写进 profile。
    bool confirmImageEgress(const AgentAttachmentPolicy::Result &result,
                            const QList<EncodedAttachment> &items);
    // ---------- 图片输入能力（#389）：只认接口给的结论 ----------
    /// 结论缓存里的一条：`source` 记是怎么知道的（models / probe / rejected）。
    struct ImageCapability {
        std::optional<bool> supports;
        QString source;
    };
    QString imageCapabilityKey(const QString &baseUrl, const QString &model,
                               const QString &authMode) const;
    /// 这个模型收不收图片：实测缓存优先，其次接口模型列表里它自己声明的；都没有给 `nullopt`。
    std::optional<bool> knownImageSupport(const QString &baseUrl, const QString &model,
                                         const QString &authMode) const;
    void rememberImageSupport(const QString &key, std::optional<bool> supports,
                              const QString &source);
    /// 向接口实测这个模型收不收图片。`done` 只会被调一次；客户端没回音时由看门狗按「没测出来」收尾，
    /// 发送流程不会因此挂住。
    void requestImageProbe(const QString &baseUrl, const QString &model, const QString &authMode,
                           const QString &apiKey, int timeoutSec,
                           std::function<void(bool ok, bool supported, const QString &summary)> done);
    /// 取消挂起的那一次图片实测（#498）：断开连接、停看门狗、清状态，`done` 不再被调。
    /// 停止、切会话、新建会话、删会话与关窗都要走它，否则旧会话的附件会自己发进新会话。
    void cancelImageProbe();
    /// 「图片输入」旁边那句判定说明：用户声明 > 实测 > 接口声明 > 内置清单的正面标注 > 发送前实测。
    QString imageSupportNote(const QString &imageInput, const QString &providerId,
                             const QString &baseUrl, const QString &model,
                             const QString &authMode) const;
    /// 把当前客户端上跟图片有关的那一个信号接上（换客户端时重新接）。
    void wireClientSignals();
    /// 消息 → 界面那一行（先走 inline 的 `viewMessage()`，再按存储补附件缩略图）。
    AgentView::Message viewMessageOf(const Agent::Message &message);
    QList<AgentView::Message> viewMessagesOf(const QList<Agent::Message> &messages);
    /// 「添加图片」与拖入文件（#389）：失败只给一行提示，不弹窗。
    void onAttachmentsPick();
    void onAttachmentFiles(const QStringList &paths);
    /// 实例现场的内容指纹（给证据新鲜度判据用）；空 = 不确定。
    QString instanceFingerprint() const;
    /**
     * 会话状态的重置入口：新建会话、切换会话、读回上一次的状态都走这里（#221 第 4 项）。
     *
     * 没有状态文件、读坏了、或者换过实例时用 `AgentRepairState::fresh()` 覆盖内存状态，
     * 不沿用上一个会话的证据；恢复说明留在 `m_pendingResume` 里，发一次就清。
     */
    void loadRepairState();
    /**
     * 新的一次处置（#209 B2-4）：清事务绑定、作废计划、清执行账本、写一份带 @p reason
     * （`AgentRepairState::Reason::*`）的 fresh 状态并载入。新建会话、换实例、崩溃转发
     * 都只走这一个入口。Auto-safe 由当前权限档决定，不再随新处置关闭。
     */
    void startIncident(const char *reason, const QString &crashKey = QString());
    /// 会话内检测到崩溃时的处理：首次发现并入当前处置并切急救；更晚的新崩溃留到回合结束处理。
    void onCrashDetectedInSession(const QString &crashKey, bool isNew);
    /// 回合结束时落地待处理的更晚新崩溃（本处置有活动事务时不自动开始）。
    void applyPendingNewCrash();
    /// `workflow.startNewIncident` 结果交回后、下一次请求前开始新处置。
    void applyNewIncidentFromTool();
    /// 切回已有会话：一样清内存账本，状态文件按 `stateForSession()` 续上（判据不变）。
    void resumeIncident();
    /// 上一次处置还有进度（没收尾、并且已经采过证据）。
    bool resumeHasProgress() const;
    /// 上一次处置的说明文字（固定英文）：`onSend` 里并进用户消息的 `modelContext`。
    QString resumeBriefing() const;
    /// 已经在办的事务 id 与它登记的工作区，从 `AgentRepairTransactionStore` 现查（不用状态副本）。
    QPair<QString, QString> liveTransaction() const;
    /// 孤儿事务给模型的一行提示（别的会话留下的活动事务，或工作区登记已失效的那一个）；
    /// 固定英文，只进用户消息的 `modelContext`。没有就回空串。
    QString orphanTransactionNotice() const;
    /// 锁定实例的一行概况（名称、MC 版本、加载器、Xmx、模组数），只进首条用户消息的
    /// `modelContext`：省掉首轮那次只为拿版本与加载器的 `instance.context`（#499 第 4 项）。
    /// 未锁实例、锁的是服务端、或读不到实例事实时回空串。
    QString lockedInstanceSummary() const;
    /// 本处置的事务 {transactionId, workspaceId}：任务状态里那个 id，active 且实例对得上才回值。
    QPair<QString, QString> incidentTransaction() const;
    /// 压缩时刻注入摘要前缀的程序状态块（#300）：实例、事务、计划、写入流水、证据与封口签名。
    /// @param maxTokens 给这份状态块的 token 上限（0 = 不限）；超了就对半砍各段条数。
    QString stateBlockForCompaction(int maxTokens = 0) const;
    /// 状态落盘：加密会话去掉证据摘要原文。
    void saveRepairState(const AgentRepairState::State &state);
    void refreshComposerChips();
    /// 把执行控制器的状态行（阶段 · 证据条数 · 预算）刷到界面。
    void refreshExecutionUi();
    /// 「思考强度」那颗胶囊：当前模型支持推理时才给 low/medium/high 三档。
    void refreshReasoningUi();
    AgentToolContext toolContext(QString *problem);
    /// 本会话的工具可用性：无副作用（不触发自动锁定），只读会话锁。工具表下发与派发前都现算。
    AgentToolAvailability toolAvailability() const;
    void updateInstanceChip();
    void showToolCardsFromHistory();
    QList<AgentView::ToolCard> toolCardsFromHistory() const;

    AgentPage *m_page = nullptr;
    OverlayHost *m_overlay = nullptr;
    AgentSessionStore m_store;
    AgentArtifactStore m_artifacts;
    /// 用户显式附加的图片与文本（#389）。自带 root，与 artifacts 同层同习惯。
    AgentAttachmentStore m_attachments;
    AgentFileTools m_files;
    AgentFileToolEngine *m_toolEngine = nullptr;
    AgentLauncherHost *m_launcherHost = nullptr;
    AgentWorkflow m_workflow;
    AgentWorkflowEngine *m_workflowEngine = nullptr;
    /// #317 E1：按需加载的内置 skill（`skill.load`）。
    AgentSkillToolEngine *m_skillTools = nullptr;
    /// 操作报告只读工具（`operations.list` / `operations.report`）：不需要实例锁。
    AgentOperationReportTools *m_operationReportTools = nullptr;
    AgentLauncherTools *m_launcherTools = nullptr;
    AgentTestLaunchToolEngine *m_testLaunchTools = nullptr;
    AgentRepairToolEngine *m_repairTools = nullptr;
    AgentModToolEngine *m_modTools = nullptr;
    AgentAutoSafe::Authorizer m_autoSafe;
    AgentPermissionMode m_permissionMode = AgentPermissionMode::Auto;
    AgentCompositeToolEngine *m_compositeEngine = nullptr;
    /// 模型与工具之间那一层（状态机/校验/预算/去重/事务与证据）；Loop 直接接它。
    AgentExecutionController *m_execution = nullptr;
    /// 本次处置的持久化状态（R7/R12）：跨回合、跨重启都活着。
    AgentRepairState::Store m_repairState;
    /// 事务记录只读一份：恢复说明里的事务 id 从这里现查（#221 第 8 项）。
    AgentRepairTransactionStore m_transactions;
    /// 启动时读到的上一次状态：`onSend` 里判断"这是继续还是新的一次处置"。
    AgentRepairState::State m_pendingResume;
    /// 下一条用户消息要自动附上的 skill id（崩溃卡片转发 / 新崩溃 / HUD / 旧会话续接，
    /// #317 E3）。附完就清空；去重由 `AgentRepairState::loadedSkills` 负责。
    QStringList m_pendingAttachSkills;
    /// 下一条消息来自 HUD：`modelContext` 加一行 Surface 提示（#317 E3）。
    bool m_pendingHudMessage = false;
    /// 下一条消息来自游戏内提问（#204）：这一行（`AgentGameAsk` 拼的那份现场）并进它的
    /// `modelContext`，发一次就清。
    QString m_pendingGameContext;
    /// 下一条消息来自游戏内提问：`sendFromGame()` 置位，`onSend()` 取走（只对这一条有效）。
    bool m_pendingGameTurn = false;
    /// 这一回合是不是游戏内提问：整轮工具表收窄到只答不改的那几样（`toolAvailability()` 读它），
    /// 回合收尾、失败、停止或从启动器重发时清掉。
    bool m_turnInGame = false;
    /// 游戏会话键 → 这次游戏用的对话 id（一次游戏一条对话；游戏结束后由 `forgetGameSession()` 清）。
    QHash<QString, QString> m_gameSessions;
    /// 本轮已经为「附件读不到」提示过一次（解析 lambda 会对每条带附件的消息都跑）。
    bool m_attachmentReadNotified = false;
    McpTrustStore m_mcpStore;
    McpManager *m_mcpManager = nullptr;
    AgentMcpToolEngine *m_mcpTools = nullptr;
    QtAgentWebTransport *m_webTransport = nullptr;
    AgentWebTools *m_webTools = nullptr;
    /// 游戏内卡片的教程图片（#204）：挑图、下载、解码；单独一条传输，和联网工具那条互不牵连。
    AgentWebPictures *m_pictures = nullptr;
    QtAgentWebTransport *m_pictureTransport = nullptr;
    AgentCommandTools *m_commandTools = nullptr;
    /// 「启动游戏」的 7 个工具（宿主由主窗口事后接上）。
    AgentPlayToolEngine *m_playTools = nullptr;
    /// 游戏内提问的 3 个只读工具（宿主由主窗口事后接上，NULL 时一律报「宿主未接入」）。
    AgentGameToolEngine *m_gameTools = nullptr;
    /// 运行中进程的只读取样（`perf.sample`）；宿主与启动器工具共用同一张表。
    AgentPerfToolEngine *m_perfTools = nullptr;
    /// JFR 录制与异常计数（`perf.jfr`）；只在「允许诊断命令」开着时下发。
    AgentJfrToolEngine *m_jfrTools = nullptr;
    QPointer<AgentMcpPage> m_mcpPage;
    AgentSession m_session;
    InstanceProvider m_instanceProvider;
    InstanceListProvider m_instanceListProvider;
    InstanceListProvider m_serverListProvider;
    DeleteInstanceHandler m_deleteInstanceHandler;
    AgentInstanceInfo m_testInstance;
    QString m_testRootPath;
    bool m_useTestInstance = false;
    AgentProviderProfile m_profile;
    QString m_testApiKey;
    AgentModelClient *m_client = nullptr;
    AgentModelClient *m_ownedClient = nullptr;
    AgentLoop *m_loop = nullptr;
    AgentTaskLedger *m_taskLedger = nullptr;
    QPointer<AgentSettingsPage> m_settingsPage;
    QMetaObject::Connection m_modelsListConnection;  ///< 设置页列模型：只连最新一次请求
    /// 图片输入结论的缓存：键 = 接口地址 | 模型 | 认证方式。
    QHash<QString, ImageCapability> m_imageCapabilities;
    /// 最近一次 `GET /models` 里各模型自己声明的图片输入能力：接口地址 → 模型 → 声明。
    QHash<QString, QHash<QString, std::optional<bool>>> m_listedImageSupport;
    /// 发送前的实测正在跑（期间再点发送直接忽略，免得发两遍）。
    bool m_imageProbePending = false;
    QMetaObject::Connection m_imageProbeConnection;
    std::function<void(bool, bool, QString)> m_imageProbeDone;
    QTimer *m_imageProbeWatchdog = nullptr;
    QTimer *m_saveTimer = nullptr;
    /// 流式增量的合并窗口（#240）：一次增量一行字，逐行重排正文与落盘会把界面线程占满。
    QTimer *m_streamTimer = nullptr;
    Agent::Message m_streamPending;
    bool m_streamPendingValid = false;
    bool m_configured = false;
    bool m_savePending = false;
    bool m_settingsOpenQueued = false;  // 让位后排了下一轮重开 API 设置页
    bool m_mcpOpenQueued = false;       // 同上，这一发是「MCP 服务器…」
    bool m_shuttingDown = false;
    /// 上一轮发出去的那份上下文用掉几分满（0–100）；≥ 70% 时输入框上方提示新建会话。
    int m_lastContextPercent = 0;
    int m_lastContextTokens = 0;
    /// 输入框上方「对话已较长」提示的阈值（§7.3）。
    static constexpr int kLongConversationPercent = 70;
    /// 合并窗口的间隔：与页面侧的「攒到下一帧再排字」一起，把长会话流式更新的开销
    /// 从「每行两次」降到「每帧一次」。
    static constexpr int kStreamFlushMs = 50;
    /// 本回合内检测到的更晚新崩溃的 crashKey；回合结束且无活动事务时自动开始新处置。
    QString m_pendingNewCrashKey;
    /// 正在等管理员授权的那一次操作（空 = 没有）。字段只在主线程读写。
    struct PendingElevation {
        QString root;       ///< 要授权的目录
        QString sessionId;  ///< 发起这次授权的会话（UAC 期间用户可能切走）
    };
    PendingElevation m_pendingElevation;
    /// 授权回来之后接着做的那一步（放行审批卡 / 排队重试）。
    std::function<void(bool)> m_elevationDone;
    /// 授权到手后要自动发出去的那句话（`完全访问` 档自动执行时没有审批卡可放行）。
    QString m_pendingElevationRetry;
};
