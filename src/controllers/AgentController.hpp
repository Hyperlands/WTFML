/**
 * @file AgentController.hpp
 * @brief 智能体 UI 与核心层的唯一接线点：会话、API 配置、流式聊天、停止/重试、加密、实例关联、导出。
 *
 * 文件工具只作用于本会话锁定的实例（Stage 1B，写入逐次确认）；不启动 MCP。所有网络只走 `AgentModelClient`；
 * 所有凭据只走 `AgentSecretStore`；所有会话落盘只走 `AgentSessionStore`。
 */

#pragma once

#include "agent/AgentArtifactStore.hpp"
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

#include <QJsonObject>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QString>

#include <functional>

class AgentMcpPage;
class AgentLaunchHost;
class AgentTestLaunchToolEngine;
class AgentRepairToolEngine;
class AgentModToolEngine;
class AgentPlayHost;
class AgentPlayToolEngine;
class AgentSkillToolEngine;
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
    /// 任务中心「查看会话」：会话还在 → 打开它并回 true；已删除 → 弹「会话不存在」并回 false。
    bool openTaskSession(Tasks::TaskId id);
    AgentFileToolEngine *toolEngine() { return m_toolEngine; }
    AgentCompositeToolEngine *compositeEngine() { return m_compositeEngine; }
    AgentWorkflow *workflow() { return &m_workflow; }
    McpManager *mcpManager() { return m_mcpManager; }
    /// 打开 MCP 服务器页（API 设置里的「MCP 服务器…」和测试入口都走它）。
    void openMcpSettings();
    /// 主窗口建好的启动器能力宿主（不转移所有权）。没有宿主时启动器工具一律拒绝。
    void setLauncherHost(AgentLauncherHost *host);
    /// 主窗口建好的「启动游戏」宿主（不转移所有权）。没接上时 play.* 一律报错。
    void setPlayHost(AgentPlayHost *host);

    /// 主窗口提供“当前主页选中的实例 + 游戏根身份”；首次实例工具调用时锁定。
    using InstanceProvider = std::function<AgentInstanceInfo()>;
    void setInstanceContextProvider(InstanceProvider provider);
    /// 当前游戏目录下的全部实例（「实例」下拉的选项；锁定的实例是否还在也按它判）。
    using InstanceListProvider = std::function<QList<AgentInstanceInfo>()>;
    void setInstanceListProvider(InstanceListProvider provider);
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
    /// 直接开工；首条用户消息附上 crash-rescue / repair-plan（#317 E3）。
    /// 没配置模型时走正常的设置页提示，不在这里偷偷替用户配一个。
    /// @param instanceId 崩的那个实例（可为空：空则按主页当前实例、第一次实例工具调用时锁定）。
    /// @param crashKey 此次崩溃的去重键（由 `AgentCrashSnapshot::crashKey()` 生成，可为空）。
    bool askAboutCrash(const QString &context, const QString &instanceId = QString(),
                       const QString &crashKey = QString());


    /// 测试专用：不经过设置页直接摆一份可用的 profile/key。
    void applyProfileForTest(const AgentProviderProfile &profile, const QString &apiKey);
    void cancelForTest() { onStop(); }
    void sendForTest(const QString &text) { onSend(text); }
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

    /// API 配好没有（`refreshApiState()` 算的那一份）。HUD 输入框据此只读 / 可写（#432 §4.3）。
    bool isConfigured() const { return m_configured; }
    /// HUD 点只读输入框：打开 API 设置。就是 `openSettings()`，覆盖层被占着时它自己会让位后排到下一轮。
    void openSettingsFromHud() { openSettings(); }

    // ---------- HUD：输入框交给智能体（方案 §4.4，去模式后只剩一种会话） ----------
    /// HUD 输入框提交：没有 HUD 会话就新开一条，然后走现有的 `onSend()`。
    /// 每条消息带 Surface 提示，首条附 play skill（#317 E3）。
    void sendFromHud(const QString &text);
    /// HUD 的确认卡：批准/拒绝走同一个审批状态机（`onApproval()`）。
    void approveFromHud(bool approved) { onApproval(approved); }
    /// HUD 的「本会话允许」：和主界面智能体页同一条路（`onSessionApproval()`）。
    void approveSessionFromHud() { onSessionApproval(); }
    /// HUD 的「停止」：和智能体页的停止同一条路（`onStop()`）。
    void stopFromHud() { onStop(); }
    /// 展开到完整界面：有 HUD 会话就选中它（已经在眼前就不动），返回有没有。
    bool showHudSession();
    /// 这一段 HUD 会话走完了（Done / Failed / Cancelled）：下一次提交另起一条（§4.1）。
    /// HUD 的状态机在 HUD 那一侧（A3/B7），走到终态时由它叫这一声。
    void endHudSession() { m_hudSessionId.clear(); }
    /// 当前会话是不是 HUD 那一条（`hud*` 信号只对它发）。
    bool isHudSession() const { return !m_hudSessionId.isEmpty() && m_session.meta.id == m_hudSessionId; }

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

    // ---------- HUD 的输出（与 `m_page->…` 并列发，只在当前会话是 HUD 会话时） ----------
    void hudMessage(AgentView::Message message);
    /// 一行工具状态（「正在查看实例…」）；结束时发空串，表示这一行收起。
    /// @p mutating 为真表示该工具的风险不是 ReadOnly / NetworkRead（含 ExternalMcp）。
    void hudToolStatus(const QString &text, bool mutating = false);
    void hudApproval(const QJsonObject &request);
    void hudApprovalHidden();
    void hudStreaming(bool streaming);
    /// 这一句没能发出去（提示词不可用、线路没配好）：HUD 收尾成失败，原因就是这句话。
    void hudFailed(const QString &reason);
    /// 一行提示（停止后「已停止生成，已保留收到的部分。」），与智能体页的 `showNotice` 同一句。
    void hudNotice(const QString &text);

public slots:
    /// 切到别的选项卡时调用：Stage 1A 选择取消不可见的后台请求，避免悄悄花钱。
    void onPageHidden();
    /// 切回智能体页：「跟随主页」的胶囊按主页此刻的实例重算（主页实例可能在别的页换过）。
    void onPageShown();

private:
    void wirePage();
    void loadInitialSession();
    void refreshSessions();
    void selectSession(const QString &sessionId);
    void discardBlankCurrent(const QString &nextId);
    void updateHeader();
    void refreshApiState();
    void scheduleSave();
    void flushSave(bool snapshot);
    void upsertAssistant(const Agent::Message &message);
    /// 流式增量的合并窗口（#240）：切会话、关窗、回合结束、回合失败时都要先刷出。
    void flushAssistantUpdate();
    void scheduleAssistantFlush();
    // 下面五个：界面那一份调用 + HUD 那一发信号，一处发完（只在 HUD 会话时发后者）。
    void upsertPageMessage(const AgentView::Message &message);
    void upsertPageToolCard(const AgentView::ToolCard &card);
    void showPageApproval(const QJsonObject &request);
    void hidePageApproval();
    void setPageStreaming(bool streaming);
    /// HUD 第一次提交：开一条空会话（复用现有的空「新对话」）并记成 HUD 会话。
    bool startHudSession();
    void removeTrailingFailedAssistant();
    QString currentApiKey() const;
    QString configurationProblem() const;
    void openSettings();
    void onSettingsSave();
    void onSettingsTest();
    /// 「拉取模型列表」：拿当前填的地址与 key 走 `GET /models`，结果回填设置页的模型下拉。
    void onSettingsModelsRequested();
    void onSettingsDeleteProfile();
    void onNewSession();
    /// 切到一条没内容的会话（当前这条空着就继续用它）；在飞请求先停、内容保留。
    bool ensureBlankSession();
    /// 输入框上方的「对话已较长」提示：本会话压缩过，或上一次请求达到预算的 70%。
    void updateLongConversationHint();
    /// 这次崩的实例：锁成会话实例（不在当前游戏目录就不锁，留给首次实例工具调用）。
    void lockCrashInstance(const QString &instanceId);
    QString crashInstanceLabel(const QString &instanceId) const;
    /// 按当前权限档同步 Auto-safe 授权器：auto/full 常开并绑定当前会话与实例，ask 关闭。
    void syncAutoSafeForPermissionMode();
    /// 把当前会话与锁定实例告诉复合引擎。
    void syncAutoSafeContext();
    void onSend(const QString &text);
    void onStop();
    void onRetry(const QString &messageId);
    void onRename(const QString &sessionId, const QString &title);
    void onPin(const QString &sessionId, bool pinned);
    void onDelete(const QString &sessionId);
    void onEncryptToggled(bool encrypted);
    void onInstanceMenuRequested();
    void onInstanceChosen(const QString &instanceId);
    void onExport(const QString &sessionId);
    AgentInstanceInfo homeInstance() const;
    QList<AgentInstanceInfo> instances() const;
    AgentInstanceInfo lockedInstance() const;
    void onApproval(bool approved);
    void onSessionApproval();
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
    /// 把当前模式的系统提示与工具闸同步给 Loop（切模式、换会话、发消息前都走它）。
    void applySkillToLoop();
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
     * （`AgentRepairState::Reason::*`）的 fresh 状态并载入。新建会话、换实例、崩溃转发、
     * play、换模式都只走这一个入口。Auto-safe 由当前权限档决定，不再随新处置关闭。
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
    /// 本处置的事务 {transactionId, workspaceId}：任务状态里那个 id，active 且实例对得上才回值。
    QPair<QString, QString> incidentTransaction() const;
    /// 压缩时刻注入摘要前缀的程序状态块（#300）：实例、事务、计划、写入流水、证据与封口签名。
    QString stateBlockForCompaction() const;
    /// 状态落盘：加密会话去掉证据摘要原文。
    void saveRepairState(const AgentRepairState::State &state);
    void refreshChipBar();
    /// 把执行控制器的状态行（阶段 · 证据条数 · 预算）刷到界面。
    void refreshExecutionUi();
    /// 「思考强度」那颗胶囊：当前模型支持推理时才给 low/medium/high 三档。
    void refreshReasoningUi();
    AgentToolContext toolContext(QString *problem);
    void updateInstanceChip();
    void showToolCardsFromHistory();
    QList<AgentView::ToolCard> toolCardsFromHistory() const;

    AgentPage *m_page = nullptr;
    OverlayHost *m_overlay = nullptr;
    AgentSessionStore m_store;
    AgentArtifactStore m_artifacts;
    AgentFileTools m_files;
    AgentFileToolEngine *m_toolEngine = nullptr;
    AgentLauncherHost *m_launcherHost = nullptr;
    AgentWorkflow m_workflow;
    AgentWorkflowEngine *m_workflowEngine = nullptr;
    /// #317 E1：按需加载的内置 skill（`skill.load`）。
    AgentSkillToolEngine *m_skillTools = nullptr;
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
    McpTrustStore m_mcpStore;
    McpManager *m_mcpManager = nullptr;
    AgentMcpToolEngine *m_mcpTools = nullptr;
    QtAgentWebTransport *m_webTransport = nullptr;
    AgentWebTools *m_webTools = nullptr;
    AgentCommandTools *m_commandTools = nullptr;
    /// 「启动游戏」的 7 个工具（宿主由主窗口事后接上）。
    AgentPlayToolEngine *m_playTools = nullptr;
    QPointer<AgentMcpPage> m_mcpPage;
    AgentSession m_session;
    InstanceProvider m_instanceProvider;
    InstanceListProvider m_instanceListProvider;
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
    /// HUD 这一次那一段会话的号。只放内存，重启后从新会话开始（方案 §4.1）。
    QString m_hudSessionId;
    /// 合并窗口的间隔：与页面侧的「攒到下一帧再排字」一起，把长会话流式更新的开销
    /// 从「每行两次」降到「每帧一次」。
    static constexpr int kStreamFlushMs = 50;
    /// 本回合内检测到的更晚新崩溃的 crashKey；回合结束且无活动事务时自动开始新处置。
    QString m_pendingNewCrashKey;
};
