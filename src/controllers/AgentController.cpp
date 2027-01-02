/**
 * @file AgentController.cpp
 * @brief 智能体页的接线与状态流转（见 .hpp）。
 *
 * 另外六份实现按职责分文件：会话在 `AgentControllerSessions.cpp`，实例与崩溃在
 * `AgentControllerInstances.cpp`，发送与停止在 `AgentControllerSend.cpp`，技能与
 * Auto-safe 在 `AgentControllerSkills.cpp`，MCP 在 `AgentControllerMcp.cpp`，
 * 模型设置在 `AgentControllerModel.cpp`；几份共用的小工具在 `AgentControllerInternals.hpp`。
 */

#include "AgentController.hpp"

#include <QCoreApplication>

#include "agent/AgentPaths.hpp"
#include "util/AppPaths.hpp"
#include "util/Elevation.hpp"
#include "agent/AgentProviderAdapters.hpp"
#include "agent/AgentRedaction.hpp"
#include "agent/AgentSecretStore.hpp"
#include "agent/AgentContextBuilder.hpp"
#include "agent/AgentContextCompactor.hpp"
#include "agent/AgentSessionLog.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentLaunchHost.hpp"
#include "agent/AgentLoaderInstall.hpp"
#include "agent/AgentLoaderTransaction.hpp"
#include "agent/AgentTestLaunchToolEngine.hpp"
#include "agent/AgentRepairHost.hpp"
#include "agent/AgentModHost.hpp"
#include "agent/AgentModToolEngine.hpp"
#include "agent/AgentPlayHost.hpp"
#include "agent/AgentPlayToolEngine.hpp"
#include "agent/AgentPerfToolEngine.hpp"
#include "agent/AgentJfrToolEngine.hpp"
#include "agent/AgentGameHost.hpp"
#include "agent/AgentGameToolEngine.hpp"
#include "agent/AgentRepairToolEngine.hpp"
#include "agent/AgentSkillToolEngine.hpp"
#include "agent/AgentOperationReportTools.hpp"
#include "agent/AgentToolDetailText.hpp"
#include "agent/AgentWebPictures.hpp"
#include "agent/McpTypes.hpp"

#include "AgentMcpPage.hpp"
#include "AgentViewTypes.hpp"
#include "InlineMessage.hpp"
#include "OverlayHost.hpp"
#include "AgentComposer.hpp"
#include "AgentMessageView.hpp"
#include "AgentPage.hpp"
#include "AgentSettingsPage.hpp"
#include "AgentToolCard.hpp"
#include "InlineMessage.hpp"
#include "agent/OpenAiCompatibleClient.hpp"
#include "OverlayHost.hpp"

#include <QDateTime>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QJsonDocument>
#include <QThread>
#include <QUrl>
#include <QSettings>
#include <QTimer>
#include <QUuid>

#include "AgentControllerInternals.hpp"

using namespace AgentControllerInternals;

namespace {

/// 压缩开始时摆在提示条上的那句话。压缩收尾只收掉**这一句**：期间别的提示（换处置、
/// 新崩溃、工具失败）不该被顺手清掉，提示条上已有的要紧话也不该被它盖掉。
QString compactingNoticeText() {
    return QCoreApplication::translate("AgentController", "正在压缩上下文…");
}

QString latestVisibleMessageId(const QList<Agent::Message> &messages) {
    for (qsizetype i = messages.size() - 1; i >= 0; --i) {
        if (messages.at(i).role != Agent::Role::Tool && !messages.at(i).id.isEmpty()) {
            return messages.at(i).id;
        }
    }
    return QString();
}

/// 找出某次工具调用（call.id）归属的可见消息 id：先按 assistant.toolCalls / tool 消息精确匹配，找不到返回空。
QString anchorForToolCall(const QList<Agent::Message> &messages, const QString &toolCallId) {
    if (toolCallId.isEmpty()) return QString();
    QString lastVisible;
    for (const Agent::Message &message : messages) {
        if (message.role != Agent::Role::Tool) {
            lastVisible = message.id;
            if (message.role == Agent::Role::Assistant) {
                for (const Agent::ToolCall &call : message.toolCalls) {
                    if (call.id == toolCallId) return message.id;
                }
            }
            continue;
        }
        if (message.toolCallId == toolCallId || message.id == toolCallId) {
            return lastVisible;
        }
    }
    return QString();
}

}  // namespace

AgentController::AgentController(AgentPage *page, OverlayHost *overlay, QObject *parent)
    : QObject(parent),
      m_page(page),
      m_overlay(overlay),
      m_store(),
      m_artifacts(),
      m_files(true) {
    QString problem;
    if (!AgentPaths::ensureDataDir(&problem) && m_page != nullptr) {
        m_page->showNotice(problem);
    }
    m_ownedClient = new OpenAiCompatibleClient(this);
    m_client = m_ownedClient;
    wireClientSignals();
    m_loop = new AgentLoop(m_client, this);
    // 工具结果超过单次上限时整份落成模型可读 artifact，上下文里只留摘要与引用。
    m_loop->setResultArtifactSink([this](const QString &toolName, const QString &content) {
        Q_UNUSED(toolName);
        if (m_session.meta.id.isEmpty()) return QString();
        QString artifactId;
        QString artifactProblem;
        if (!m_artifacts.putModelReadable(m_session.meta.id, content, &artifactId, &artifactProblem)) {
            return QString();
        }
        return artifactId;
    });
    m_taskLedger = new AgentTaskLedger(&m_workflow, this);
    m_taskLedger->setContextProvider([this] {
        return AgentTaskLedger::Context{m_session.meta.id, m_session.meta.instanceLock.clientId(),
                                        m_session.meta.instanceLock.name};
    });
    m_taskLedger->attach(m_loop);
    m_toolEngine = new AgentFileToolEngine(
        &m_files, &m_artifacts, [this](QString *problem) { return toolContext(problem); });
    m_toolEngine->setStrictEgress(AgentSettings::strictEgress());
    // Stage 2：文件工具 + 启动器工具 + 工作流工具合成一个引擎交给 Loop。技能白名单与
    // “写步骤必须在已批准计划里”这两道闸在复合层，子引擎不知道当前是哪个会话。
    m_workflow.setSkill(usableSkill(QStringLiteral("general")));
    m_launcherTools = new AgentLauncherTools(
        nullptr, [this](QString *problem) { return toolContext(problem); });
    m_launcherTools->setStrictEgress(AgentSettings::strictEgress());
    m_testLaunchTools = new AgentTestLaunchToolEngine(
        nullptr, [this](QString *problem) { return toolContext(problem); });
    m_repairTools = new AgentRepairToolEngine(
        nullptr, nullptr, [this](QString *problem) { return toolContext(problem); });
    // Stage 5.4：模组兼容、文件校验、修复与核心文件修复。平台查询/下载经 AgentModHost。
    m_modTools = new AgentModToolEngine(
        nullptr, nullptr, [this](QString *problem) { return toolContext(problem); }, this,
        nullptr);
    m_modTools->setArtifactStore(&m_artifacts);
    m_workflowEngine = new AgentWorkflowEngine(&m_workflow);
    m_workflowEngine->setInstanceNameProvider([this] { return m_session.meta.instanceLock.name; });
    // #317 E1：按需加载的内置 skill（`skill.load`）。只读，不走审批。
    m_skillTools = new AgentSkillToolEngine;
    // 操作报告（升级失败、导入、迁移的原因报告）在启动器数据目录里：不需要实例锁，
    // 报告 id 是唯一入口，路径只由 `OperationReport::reportPath()` 拼。
    m_operationReportTools = new AgentOperationReportTools(
        &m_artifacts, [this] { return m_session.meta.id; });
    // Stage 2A：MCP。确认闸在 McpTrustStore，生命周期在 McpManager；这里的引擎只管
    // 逐次审批与异步交付。配置读不出来就当作没有服务器，不阻断其它功能。
    QString mcpProblem;
    m_mcpManager = new McpManager(&m_mcpStore, this);
    if (!m_mcpManager->reload(&mcpProblem) && m_page != nullptr) {
        m_page->showNotice(QCoreApplication::translate("AgentController", "MCP 配置读取失败：%1").arg(mcpProblem));
    }
    m_mcpTools = new AgentMcpToolEngine(
        m_mcpManager, [this](QString *problem) { return toolContext(problem); }, this);
    // 联网与固定诊断命令。联网默认可用，搜索服务按设置选；诊断命令默认关闭。
    m_webTransport = new QtAgentWebTransport(this);
    m_webTools = new AgentWebTools(
        m_webTransport, [this](QString *problem) { return toolContext(problem); }, this);
    m_webTools->setHistoryProvider([this] { return m_session.messages; });
    // 游戏内卡片的教程图片（#204）：挑图、下载、解码。另起一条传输 —— 取消一轮提问会对
    // 联网工具那条调 `abortAll()`，共用会把正在下的图一起掐掉。
    m_pictureTransport = new QtAgentWebTransport(this);
    m_pictures = new AgentWebPictures(m_pictureTransport, this);
    m_webTools->setPictures(m_pictures);
    m_commandTools = new AgentCommandTools(
        [this](QString *problem) { return toolContext(problem); }, this);
    // 「启动游戏」（HUD 的 play 技能）：7 个工具只认宿主那张表，宿主由主窗口事后接上
    // （`setPlayHost()`）。不接上时工具调用一律回「宿主未接入」，不会偷偷降级。
    m_playTools = new AgentPlayToolEngine(nullptr);
    // 游戏内提问（#204）：3 个只读查询，宿主由主窗口事后接上（`setGameHost()`）。
    m_gameTools = new AgentGameToolEngine(nullptr);
    // 运行中进程的只读取样（`perf.sample`）：宿主与启动器工具共用同一张表。
    m_perfTools = new AgentPerfToolEngine(
        nullptr, [this](QString *problem) { return toolContext(problem); });
    // JFR 录制（`perf.jfr`）：跑 jcmd / jfr，Command 档，每次审批。
    m_jfrTools = new AgentJfrToolEngine(
        nullptr, [this](QString *problem) { return toolContext(problem); }, this);
    m_permissionMode = AgentSettings::permissionMode();
    m_compositeEngine = new AgentCompositeToolEngine;
    m_compositeEngine->addEngine(m_toolEngine);
    m_compositeEngine->addEngine(m_launcherTools);
    m_compositeEngine->addEngine(m_testLaunchTools);
    m_compositeEngine->addEngine(m_repairTools);
    m_compositeEngine->addEngine(m_modTools);
    m_compositeEngine->addEngine(m_workflowEngine);
    m_compositeEngine->addEngine(m_skillTools);
    m_compositeEngine->addEngine(m_operationReportTools);
    m_compositeEngine->addEngine(m_mcpTools);
    m_compositeEngine->addEngine(m_webTools);
    m_compositeEngine->addEngine(m_commandTools);
    m_compositeEngine->addEngine(m_playTools);
    m_compositeEngine->addEngine(m_gameTools);
    m_compositeEngine->addEngine(m_perfTools);
    m_compositeEngine->addEngine(m_jfrTools);
    // #498：「正在写回实例文件」由引擎现答 —— 停在审批卡上、回滚时任务中心照样能取消。
    m_taskLedger->setCommittingProvider([this] {
        return m_compositeEngine != nullptr && m_compositeEngine->committing();
    });
    m_compositeEngine->setWorkflow(&m_workflow);
    m_compositeEngine->setStrictEgress(AgentSettings::strictEgress());
    m_compositeEngine->setPermissionMode(m_permissionMode);
    m_compositeEngine->setAvailabilityProvider([this] { return toolAvailability(); });
    m_playTools->setStrictEgress(AgentSettings::strictEgress());
    m_playTools->setPermissionMode(m_permissionMode);
    // 平台查询的会话放行按会话记：会话换了就得重新确认。
    m_playTools->setSessionKeyProvider([this] { return m_session.meta.id; });
    // `play.instances` 默认那档要点名会话锁定的实例：现查会话，不留副本。
    m_playTools->setLockedInstanceIdProvider([this] {
        return m_session.meta.instanceLock.clientId();
    });
    // #317：Auto-safe 授权器由权限档驱动（auto / full 常开，继续负责事务绑定与 audit.json 审计）。
    m_compositeEngine->setAutoSafe(&m_autoSafe);
    // 事务工具读同一份授权：开关状态只有一个来源，验证失败自动回滚也看它。
    m_repairTools->setAutoSafe(&m_autoSafe);
    // #209 B2-3：Auto-safe 的事务与工作区不再自己留副本，每次工具调用前从本处置的任务状态现查。
    m_compositeEngine->setTransactionSource([this]() { return incidentTransaction(); });
    m_compositeEngine->setAutoExecutedSink(
        [this](const AgentApprovalPolicy::AutoExecutedRecord &record) {
            recordAutoExecuted(record);
        });
    syncAutoSafeForPermissionMode();
    // 模型 → 执行控制器 → 复合引擎 → 各工具。状态机、参数校验、预算、去重都在中间这一层。
    m_execution = new AgentExecutionController();
    m_execution->setEngine(m_compositeEngine);
    m_execution->setWorkflow(&m_workflow);
    // 控制器自己那两个工具也按同一份可用性过滤（游戏内提问那一回合只留上报阻塞）。
    m_execution->setAvailabilityProvider([this] { return toolAvailability(); });
    // 权限档（#B3）：只读工具的追加预算申请在「自动审批」/「完全访问」下自动放行。
    m_execution->setPermissionMode(m_permissionMode);
    m_execution->onCrashDetected = [this](const QString &crashKey, bool isNew) {
        onCrashDetectedInSession(crashKey, isNew);
    };
    m_loop->setToolEngine(m_execution);
    // 压缩那一刻由控制器现算一份程序状态块（#300）：工具层与事务记录都在它手里。
    m_loop->setStateBlockProvider([this](int maxTokens) {
        return stateBlockForCompaction(maxTokens);
    });
    m_saveTimer = new QTimer(this);
    m_saveTimer->setSingleShot(true);
    m_saveTimer->setInterval(2000);
    connect(m_saveTimer, &QTimer::timeout, this, [this] {
        if (m_savePending) flushSave(false);
    });
    // 流式增量先攒着：一段正文只排一次字、只排一次落盘（#240）。
    m_streamTimer = new QTimer(this);
    m_streamTimer->setSingleShot(true);
    m_streamTimer->setInterval(kStreamFlushMs);
    connect(m_streamTimer, &QTimer::timeout, this, [this] { flushAssistantUpdate(); });

    const QList<AgentProviderProfile> profiles = AgentSettings::profiles();
    const QString active = AgentSettings::activeProfileId();
    for (const AgentProviderProfile &profile : profiles) {
        if (profile.id == active) {
            m_profile = profile;
            break;
        }
    }
    if (!m_profile.isValid() && !profiles.isEmpty()) {
        m_profile = profiles.constFirst();
    }
    // 只迁移从盘上读到的配置。不能把历史密钥绑定给默认地址或尚未保存的草稿。
    if (m_profile.isValid() && !m_profile.endpointBoundSecret &&
        !m_profile.id.startsWith(QLatin1String("model-"), Qt::CaseInsensitive) &&
        !m_profile.id.startsWith(QLatin1String("web-search-"), Qt::CaseInsensitive)) {
        const QString slot = AgentProviderAdapters::modelSecretId(m_profile);
        if (!slot.isEmpty()) {
            bool bound = AgentSecretStore::hasSecret(slot);
            if (!bound) {
                const auto legacy = AgentSecretStore::read(m_profile.id);
                bound = legacy.ok && AgentSecretStore::write(slot, legacy.secret) &&
                        AgentSecretStore::read(slot).secret == legacy.secret;
            }
            if (bound) {
                m_profile.endpointBoundSecret = true;
                if (AgentSettings::saveProfile(m_profile) && !AgentSecretStore::clear(m_profile.id))
                    qWarning() << "Could not clear legacy model credential";
            }
        }
    }
    if (m_profile.isValid() && !m_profile.modelLimitsManual && !m_profile.modelLimitsFromInterface) {
        QString baseUrl = m_profile.baseUrl.trimmed();
        while (baseUrl.endsWith(QLatin1Char('/'))) baseUrl.chop(1);
        auto provider = AgentProviderCatalog::matchBaseUrl(baseUrl);
        if (provider.id.isEmpty() && QUrl(baseUrl).path().isEmpty()) {
            provider = AgentProviderCatalog::matchBaseUrl(baseUrl + QStringLiteral("/v1"));
        }
        const auto model = AgentProviderCatalog::findModel(provider.id, m_profile.model);
        const int context = model.contextWindow > 0 ? model.contextWindow : m_profile.contextWindow;
        const int output = model.maxOutput > 0 ? model.maxOutput : m_profile.maxOutput;
        if (context != m_profile.contextWindow || output != m_profile.maxOutput) {
            AgentProviderProfile updated = m_profile;
            updated.contextWindow = context;
            updated.maxOutput = output;
            if (updated.validateEnumFields(nullptr)) {
                m_profile = updated;
                AgentSettings::saveProfile(m_profile);
            }
        }
    }
    if (m_profile.id.isEmpty()) {
        m_profile.id = QStringLiteral("default");
        m_profile.name = QCoreApplication::translate("AgentController", "默认模型服务");
        m_profile.baseUrl = QStringLiteral("https://api.openai.com/v1");
        m_profile.model = QStringLiteral("gpt-4o-mini");
    }

    wirePage();
    connect(m_loop, &AgentLoop::stateChanged, this, [this](AgentLoop::State state) {
        // 「忙」只认循环自己的定义（含工具执行、等确认），别在这里另写一份：
        // 否则每次调工具都会发一次「不忙」，HUD 小方收起、完整页「发送」亮起。
        setPageStreaming(m_loop->busy());
        if (!m_webCallId.isEmpty() &&
            (state == AgentLoop::State::AwaitingApproval || state == AgentLoop::State::ExecutingTool)) {
            refreshWebCard(m_webCallId, QStringLiteral("web.search"));
        }
        if (state == AgentLoop::State::Preparing || state == AgentLoop::State::Compacting ||
            state == AgentLoop::State::Requesting) {
            refreshApiState();
        }
        if (state == AgentLoop::State::Compacting && m_page != nullptr &&
            m_page->noticeText().isEmpty()) {
            m_page->showNotice(compactingNoticeText());
        }
    });
    connect(m_loop, &AgentLoop::assistantUpdated, this,
            [this](const Agent::Message &message) {
                // 流式增量一次一行字：攒到窗口结束再排一次字、落一次盘（#240）。
                m_streamPending = message;
                m_streamPendingValid = true;
                scheduleAssistantFlush();
            });
    connect(m_loop, &AgentLoop::turnFailed, this, [this](const Agent::Error &error) {
        // 失败收尾前先把手里的正文刷进会话，再走原来的失败处理。
        m_turnInGame = false;
        flushAssistantUpdate();
        noteUnfinishedIncident();
        m_session.pendingApproval = {};
        // 过期审批不能留到下次启动：失败收尾后立刻落盘，不等保存节流（用户可能马上就关窗）。
        flushSave(false);
        if (m_page != nullptr) {
            setPageStreaming(false);
            hidePageApproval();
            m_page->showNotice(
                error.message,
                error.kind == Agent::ErrorKind::ContextOverflow
                    ? QCoreApplication::translate("AgentController", "新建会话")
                    : QString());
        }
    });
    connect(m_loop, &AgentLoop::replyTruncated, this, [this](const Agent::Message &) {
        const QString notice = QCoreApplication::translate(
            "AgentController",
            "回复达到单次输出上限被截断，已保留收到的部分。"
            "可在「API 与模型设置」里调大「单次最多输出」后重试。");
        if (m_page != nullptr) m_page->showNotice(notice);
        emit hudNotice(notice);
    });
    connect(m_loop, &AgentLoop::turnFinished, this, [this](const Agent::Message &message) {
        // 收尾这一份就是终态：攒着的流式旧稿（状态还是 Streaming）一定得丢掉，
        // 否则它晚一步落地，会话又回到「正在生成…」。
        m_turnInGame = false;
        m_streamTimer->stop();
        m_streamPendingValid = false;
        m_streamPending = {};
        upsertAssistant(message);
        m_session.pendingApproval = {};
        noteUnfinishedIncident();
        m_saveTimer->stop();
        flushSave(true);
        if (m_page != nullptr) {
            setPageStreaming(false);
            hidePageApproval();
            // 出错的那句已经在消息行上（带「重试」），不再弹居中提示条重复一遍；
            // 只有这条消息没 id、进不了消息列（upsertAssistant 直接丢）时才用提示条兜底。
            if (message.id.isEmpty() && !message.errorText.isEmpty()) m_page->showNotice(message.errorText);
        }
        applyPendingNewCrash();
        refreshSessions();
        // 授权到手之后攒下的那一句「可以重试了」：这一轮收尾了才发（发在轮中间会被 busy 挡掉）。
        if (!m_pendingElevationRetry.isEmpty()) QTimer::singleShot(200, this, [this] { flushElevationRetry(); });
    });
    connect(m_loop, &AgentLoop::streamUsageUnsupported, this, [this](const QString &profileId) {
        // 端点不认 `stream_options`：写进配置，下次启动直接不发，不必先撞一次 400。
        if (m_profile.id != profileId || m_profile.streamUsageUnsupported) return;
        m_profile.streamUsageUnsupported = true;
        AgentSettings::saveProfile(m_profile, nullptr);
    });
    connect(m_loop, &AgentLoop::requestUsageRecorded, this,
            [this](const QString &sessionId, const Agent::RequestUsage &record) {
                if (sessionId.isEmpty()) return;
                if (sessionId == m_session.meta.id) {
                    AgentSessionLog::appendRequestUsage(sessionId, record);
                    m_session.recordRequestUsage(record.usage);
                    if (!m_shuttingDown) scheduleSave();
                    return;
                }
                // 取消回调可能在切换会话后到达，仍归到发起请求时的会话。
                AgentSession previous;
                if (!m_store.load(sessionId, &previous) ||
                    previous.meta.deletionState != QLatin1String("none")) return;
                AgentSessionLog::appendRequestUsage(sessionId, record);
                previous.recordRequestUsage(record.usage);
                // 迟到的是旧会话的用量：保留它原来的 updatedAt，别把旧会话顶到列表最前。
                m_store.save(previous, false, nullptr, /*keepUpdatedAt=*/true);
            });
    connect(m_loop, &AgentLoop::messageAdded, this, [this](const Agent::Message &message) {
        if (message.role == Agent::Role::Tool) {
            m_session.messages.append(message);
            if (m_webCallId == message.toolCallId) m_webCallId.clear();
            refreshWebCard(message.toolCallId, message.toolName);  // 停止、中断时只有这一处
            scheduleSave();
            return;
        }
        if (message.role == Agent::Role::Assistant) {
            // 带 tool_calls 的 assistant 终稿也在这里落一次：它后面紧跟着工具结果，只靠流式快照
            // （单槽，会被下一轮的流式更新盖掉）会把 tool_calls 丢在盘外（#289）。
            // 终态这一份同样要收掉攒着的流式旧稿：几十毫秒后定时器到点，会把同一条消息再推一次，
            // HUD 那边出字就收起工具状态小方，违背「整轮不中途收起」（#293-3）。
            m_streamTimer->stop();
            m_streamPendingValid = false;
            m_streamPending = {};
            upsertAssistant(message);
        }
    });
    connect(m_loop, &AgentLoop::toolCallStarted, this, [this](const Agent::ToolCall &call) {
        // 单会话工具调用上限按会话累计（跨回合、跨重启），落进会话元数据。
        m_session.meta.toolCalls += 1;
        scheduleSave();
        if (m_page == nullptr) return;
        if (refreshWebCard(call.id, call.name)) {
            m_webCallId = call.id;
            return;
        }
        AgentView::ToolCard card;
        card.id = call.id;
        card.afterMessageId = anchorForToolCall(m_session.messages, call.id);
        if (card.afterMessageId.isEmpty()) {
            card.afterMessageId = latestVisibleMessageId(m_session.messages);
        }
        card.title = toolCardTitle(call.name);
        card.summary = QCoreApplication::translate("AgentController", "参数已接收");
        card.detail = AgentToolDetailText::format(call.name, call.arguments);
        card.rawDetail = QString::fromUtf8(
            QJsonDocument(call.arguments).toJson(QJsonDocument::Indented));
        card.status = AgentView::ToolCardStatus::Running;
        card.mutating = toolIsMutating(call.name);
        upsertPageToolCard(card);
    });
    connect(m_loop, &AgentLoop::toolCallFinished, this,
            [this](const Agent::ToolCall &call, const AgentToolResult &result) {
                if (m_page == nullptr || refreshWebCard(call.id, call.name)) return;
                AgentView::ToolCard card;
                card.id = call.id;
                card.afterMessageId = anchorForToolCall(m_session.messages, call.id);
                if (card.afterMessageId.isEmpty()) {
                    card.afterMessageId = latestVisibleMessageId(m_session.messages);
                }
                card.title = toolCardTitle(call.name);
                const AgentToolDetailText::CardText text = AgentToolDetailText::cardText(
                    call.name, result.status == AgentToolResult::Status::Ok, result.error.kind,
                    result.summary, result.data);
                card.summary = text.summary;
                card.detail = text.detail;
                card.rawDetail = QString::fromUtf8(
                    QJsonDocument(result.data).toJson(QJsonDocument::Indented));
                card.status = toolCardStatus(text.outcome);
                card.mutating = toolIsMutating(call.name);
                upsertPageToolCard(card);
            });
    connect(m_loop, &AgentLoop::toolCallFinished, this,
            [this](const Agent::ToolCall &call, const AgentToolResult &result) {
                if (result.status == AgentToolResult::Status::Ok &&
                    AgentToolRegistry::internalName(call.name) ==
                        QStringLiteral("workflow.startNewIncident")) {
                    applyNewIncidentFromTool();
                }
            });
    connect(m_loop, &AgentLoop::approvalRequested, this,
            [this](const QString &approvalId, const Agent::ToolCall &call,
                   const QJsonObject &request) {
                AgentSessionLog::append(
                    m_session.meta.id, QStringLiteral("approval"),
                    QStringLiteral("requested id=%1 approvalId=%2 tool=%3 reason=%4")
                        .arg(call.id, approvalId,
                             AgentToolRegistry::internalName(call.name),
                             request.value(QStringLiteral("autoSafeReason")).toString()
                                 .left(200)));
                m_session.pendingApproval = request;
                m_session.pendingApproval.insert(QStringLiteral("approvalId"), approvalId);
                // 卡还没点下去就先告诉用户「这一下要管理员」：不等他点了才知道还要过一遭 UAC。
                const QString elevationRoot = elevationRootForApproval(request);
                if (!elevationRoot.isEmpty() && !Elevation::writable(elevationRoot)) {
                    QJsonObject elevation{
                        {QStringLiteral("root"), elevationRoot},
                        {QStringLiteral("text"),
                         QCoreApplication::translate(
                             "AgentController",
                             "该文件夹当前仅有读取权限。选择「允许」后，Windows 会显示一次管理员确认，"
                             "授权长期有效。")}};
                    m_session.pendingApproval.insert(QStringLiteral("elevation"), elevation);
                }
                flushSave(true);
                showPageApproval(m_session.pendingApproval);
            });
    // 同一批里被上一张合并卡盖住的只读调用：审计逐条记下放行来源。
    connect(m_loop, &AgentLoop::batchApprovalApplied, this,
            [this](const Agent::ToolCall &call, const QString &approvalId) {
                AgentSessionLog::append(
                    m_session.meta.id, QStringLiteral("approval"),
                    QStringLiteral("batch-auto id=%1 approvalId=%2 tool=%3 source=batch-card")
                        .arg(call.id, approvalId, AgentToolRegistry::internalName(call.name)));
            });

    loadInitialSession();
    syncAutoSafeForPermissionMode();
    refreshComposerChips();
    refreshApiState();
}

AgentController::~AgentController() { shutdown(); }

void AgentController::loadWebPicture(const QString &id,
                                     std::function<void(const QImage &image, const QString &site)> done) {
    // 已经 shutdown（挑图器删掉了）：照样回一次空图，调用方不用另外判。
    if (m_pictures == nullptr) {
        if (done) done(QImage(), QString());
        return;
    }
    m_pictures->load(id, std::move(done));
}


void AgentController::wirePage() {
    if (m_page == nullptr) return;
    connect(m_page, &AgentPage::newSessionRequested, this, &AgentController::onNewSession);
    connect(m_page, &AgentPage::sessionSelected, this, &AgentController::selectSession);
    connect(m_page, &AgentPage::sendRequested, this, &AgentController::onSend);
    connect(m_page, &AgentPage::attachmentsPickRequested, this, &AgentController::onAttachmentsPick);
    connect(m_page, &AgentPage::attachmentFilesProvided, this, &AgentController::onAttachmentFiles);
    connect(m_page, &AgentPage::stopRequested, this, &AgentController::onStop);
    connect(m_page, &AgentPage::settingsRequested, this, &AgentController::openSettings);
    connect(m_page, &AgentPage::retryRequested, this, &AgentController::onRetry);
    connect(m_page, &AgentPage::continueRequested, this, &AgentController::onContinue);
    connect(m_page, &AgentPage::sessionRenameRequested, this, &AgentController::onRename);
    connect(m_page, &AgentPage::sessionPinRequested, this, &AgentController::onPin);
    connect(m_page, &AgentPage::sessionDeleteRequested, this, &AgentController::onDelete);
    connect(m_page, &AgentPage::encryptToggled, this, &AgentController::onEncryptToggled);
    connect(m_page, &AgentPage::storageHistoryRequested, this, &AgentController::onStorageHistoryRequested);
    connect(m_page, &AgentPage::approvalAllowed, this, [this](const QString &) { onApproval(true); });
    connect(m_page, &AgentPage::approvalDenied, this, [this](const QString &) { onApproval(false); });
    connect(m_page, &AgentPage::approvalSessionAllowed, this, [this](const QString &) {
        onSessionApproval();
    });
    connect(m_page, &AgentPage::instanceChipRequested, this, &AgentController::onInstanceMenuRequested);
    connect(m_page, &AgentPage::instanceSummaryRequested, this, &AgentController::onInstanceSummaryRequested);
    connect(m_page, &AgentPage::instanceChosen, this, &AgentController::onInstanceChosen);
    connect(m_page, &AgentPage::sessionExportRequested, this, &AgentController::onExport);
    connect(m_page, &AgentPage::permissionModeChosen, this, [this](const QString &modeKey) {
        setPermissionMode(AgentSettings::permissionModeFromKey(modeKey));
    });
    connect(m_page, &AgentPage::strictEgressDisableRequested, this,
            [this] { applyStrictEgress(false); });
    connect(m_page, &AgentPage::autoExecutedUndoRequested, this,
            &AgentController::onAutoExecutedUndo);
    connect(m_page, &AgentPage::reasoningLevelChosen, this, [this](const QString &level) {
        m_profile.reasoningEffort = level;
        AgentSettings::saveProfile(m_profile, nullptr);
        applySkillToLoop();
    });
    // 服务端报的错进会话日志：tool_call_id 不配对、上下文超限、401 这类全靠这一行定位。
    connect(m_loop, &AgentLoop::turnFailed, this, [this](const Agent::Error &error) {
        AgentSessionLog::append(
            m_session.meta.id, QStringLiteral("error"),
            QStringLiteral("turn failed kind=%1 http=%2 retryable=%3 message=%4")
                .arg(Agent::errorKey(error.kind))
                .arg(error.httpStatus)
                .arg(error.retryable ? 1 : 0)
                .arg(error.message.left(600)));
    });
    connect(m_loop, &AgentLoop::contextBudgetUpdated, this,
            [this](int usedPercent, int estimatedTokens) {
                m_lastContextPercent = usedPercent;
                m_lastContextTokens = estimatedTokens;
                updateLongConversationHint();
            });
    connect(m_loop, &AgentLoop::compacted, this,
            [this](const AgentContextCompactor::State &state) {
                m_session.summary = state.toJson();
                // 压缩投影会捡回历史里的 skill 正文；没捡回来的才允许 skill.load 回全文（#317）。
                if (m_execution != nullptr) {
                    m_execution->setCompacted(
                        true, AgentContextCompactor::skillIdsInContext(m_loop->history()));
                }
                // 端点返回 ContextOverflow 后触发压缩时，末尾可能留着上一趟的空流式占位气泡；
                // 先移掉它再插压缩说明，保证说明行排在本轮助手消息之前（与 85% 主动压缩一致）。
                while (!m_session.messages.isEmpty()) {
                    const Agent::Message &tail = m_session.messages.constLast();
                    if (tail.role != Agent::Role::Assistant ||
                        tail.status != Agent::MessageStatus::Streaming ||
                        !tail.content.isEmpty() || !tail.reasoning.isEmpty() ||
                        !tail.toolCalls.isEmpty()) {
                        break;
                    }
                    const QString staleId = tail.id;
                    m_session.messages.removeLast();
                    if (m_page != nullptr) m_page->removeMessage(staleId);
                }
                Agent::Message note;
                note.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
                note.role = Agent::Role::System;
                note.status = Agent::MessageStatus::Complete;
                note.createdAt = QDateTime::currentDateTimeUtc();
                note.content = QCoreApplication::translate("AgentController",
                                                           "早先的对话已压缩为摘要。");
                m_session.messages.append(note);
                if (m_page != nullptr) {
                    upsertPageMessage(viewMessageOf(note));
                    if (m_page->noticeText() == compactingNoticeText()) m_page->showNotice(QString());
                }
                AgentSessionLog::append(
                    m_session.meta.id, QStringLiteral("compaction"),
                    QStringLiteral("summary chars=%1 compactCount=%2 covered=%3 stateBlock chars=%4")
                        .arg(state.summary.size())
                        .arg(state.compactCount)
                        .arg(state.coveredThroughId)
                        .arg(state.stateBlock.size()));
                updateLongConversationHint();
                flushSave(true);
                refreshSessions();
            });
    // 每条工具结果都进这一行的会话日志：诊断"卡住/等很久/id 对不上"时先看这里。
    connect(m_loop, &AgentLoop::toolCallStarted, this,
            [this](const Agent::ToolCall &call) {
                const QString arguments =
                    QString::fromUtf8(QJsonDocument(call.arguments)
                                          .toJson(QJsonDocument::Compact))
                        .left(400);
                const bool encrypted = m_session.meta.encrypted;
                AgentSessionLog::append(
                    m_session.meta.id, QStringLiteral("tool"),
                    QStringLiteral("start id=%1 name=%2 %3=%4")
                        .arg(call.id, AgentToolRegistry::internalName(call.name),
                             encrypted ? QStringLiteral("argsHash") : QStringLiteral("args"),
                             AgentSessionLog::protectSensitiveText(arguments, encrypted)));
            });
    connect(m_loop, &AgentLoop::toolCallFinished, this,
            [this](const Agent::ToolCall &call, const AgentToolResult &result) {
                refreshExecutionUi();
                // 工具已经撞上「要管理员」：把它变成一次真的授权（而不是又一句「需要用户处理」）。
                // 拿到权限后等这一轮收尾，再把「可以重试了」发出去。
                if (result.status == AgentToolResult::Status::Error &&
                    result.data.value(QStringLiteral("errorCode")).toString() ==
                        QLatin1String("elevation_required")) {
                    const QString root = result.data.value(QStringLiteral("path")).toString();
                    if (!root.isEmpty()) {
                        ensureGameRootWritable(root, [this](bool granted) {
                            if (!granted) return;
                            m_pendingElevationRetry = QCoreApplication::translate(
                                "AgentController",
                                "已获得管理员写权限，请重试刚才失败的操作。");
                            flushElevationRetry();
                        });
                    }
                }
                const QString tool = AgentToolRegistry::internalName(call.name);
                const bool encrypted = m_session.meta.encrypted;
                AgentSessionLog::append(
                    m_session.meta.id, QStringLiteral("tool"),
                    QStringLiteral("done id=%1 name=%2 status=%3 %4=%5")
                        .arg(call.id, tool,
                             result.status == AgentToolResult::Status::Ok
                                 ? QStringLiteral("ok")
                                 : AgentToolResult::Status::Pending == result.status
                                       ? QStringLiteral("pending")
                                       : QStringLiteral("error"),
                             encrypted ? QStringLiteral("summaryHash") : QStringLiteral("summary"),
                             AgentSessionLog::protectSensitiveText(
                                 result.summary.left(300), encrypted)));
                if (tool == QStringLiteral("repair.begin") &&
                    result.status == AgentToolResult::Status::Ok && m_autoSafe.enabled()) {
                    refreshExecutionUi();
                }
                if (tool == QStringLiteral("repair.finish")) {
                    // 事务收尾不关 Auto-safe（开关是「这次对话」的）：只把事务绑定清掉，
                    // 等下一个 `repair.begin` 再绑。审计在复合层按这笔事务写好并挂在结果上。
                    const QJsonObject audit =
                        result.data.value(QStringLiteral("autoSafeAudit")).toObject();
                    if (m_autoSafe.enabled() || !audit.isEmpty()) {
                        m_autoSafe.bindTransaction(QString(), QString());
                        refreshExecutionUi();
                    }
                }
            });
}

void AgentController::shutdown() {
    if (m_shuttingDown) return;
    m_shuttingDown = true;
    // 先刷窗口里攒着的那段正文，再停存盘定时器：刷出会排一次存盘，那个定时器在这儿之后
    // 没有机会再跑，顺序反了这一次存盘就丢了。
    flushAssistantUpdate();
    if (m_saveTimer != nullptr) m_saveTimer->stop();
    // #498：挂起的图片实测一并收掉（看门狗最长 35 秒），否则关窗后它的回调会去碰已销毁的会话。
    cancelImageProbe();
    // #498：提权线程回来之后不再放行任何审批卡 / 重试。
    m_elevationDone = nullptr;
    m_pendingElevation = {};
    if (m_loop != nullptr && m_loop->busy()) {
        m_loop->cancel();
    }
    if (!m_session.meta.id.isEmpty()) {
        m_store.save(m_session, false, nullptr);
    }
    m_attachments.clearCaches();
    if (m_settingsPage != nullptr) {
        m_settingsPage->close();
    }
    stopMcpServers();
    if (m_toolEngine != nullptr) {
        m_toolEngine->cancelPending();
        // #498：测试启动 / 修复事务 / 模组三个引擎是堆上分配的非 QObject，从前 shutdown()
        // 不 cancel 也不 delete —— 关闭后来自宿主或 QtConcurrent 的晚到回调直接访问已销毁对象。
        // 先取消（提交中的事务拒绝取消，等它落定），再删；晚到的回调靠引擎里的存活令牌直接返回。
        if (m_testLaunchTools != nullptr) m_testLaunchTools->cancelPending();
        if (m_repairTools != nullptr) m_repairTools->cancelPending();
        if (m_modTools != nullptr) m_modTools->cancelPending();
        if (m_gameTools != nullptr) m_gameTools->cancelPending();
        if (m_perfTools != nullptr) m_perfTools->cancelPending();
        if (m_jfrTools != nullptr) m_jfrTools->cancelPending();
        if (m_loop != nullptr) m_loop->setToolEngine(nullptr);
        delete m_execution;
        m_execution = nullptr;
        delete m_compositeEngine;
        m_compositeEngine = nullptr;
        delete m_launcherTools;
        m_launcherTools = nullptr;
        delete m_testLaunchTools;
        m_testLaunchTools = nullptr;
        delete m_repairTools;
        m_repairTools = nullptr;
        delete m_modTools;
        m_modTools = nullptr;
        delete m_workflowEngine;
        m_workflowEngine = nullptr;
        delete m_skillTools;
        m_skillTools = nullptr;
        delete m_operationReportTools;
        m_operationReportTools = nullptr;
        delete m_mcpTools;
        m_mcpTools = nullptr;
        delete m_webTools;
        m_webTools = nullptr;
        // 顺序要紧：`m_webTools` 在途的取图回调还会用 `m_pictures`，所以先删它，再删挑图器与它那条传输。
        delete m_pictures;
        m_pictures = nullptr;
        delete m_pictureTransport;
        m_pictureTransport = nullptr;
        delete m_commandTools;
        m_commandTools = nullptr;
        delete m_playTools;
        m_playTools = nullptr;
        delete m_gameTools;
        m_gameTools = nullptr;
        delete m_perfTools;
        m_perfTools = nullptr;
        delete m_jfrTools;
        m_jfrTools = nullptr;
        delete m_toolEngine;
        m_toolEngine = nullptr;
    }
}

void AgentController::setModelClientForTest(AgentModelClient *client) {
    if (client == nullptr || client == m_client) return;
    if (m_loop->busy()) m_loop->cancel();
    if (m_ownedClient != nullptr) {
        m_ownedClient->deleteLater();
        m_ownedClient = nullptr;
    }
    m_client = client;
    wireClientSignals();
    m_loop->setClient(client);
}

void AgentController::applyProfileForTest(const AgentProviderProfile &profile,
                                          const QString &apiKey) {
    m_profile = profile;
    m_testApiKey = apiKey;
    refreshApiState();
}

void AgentController::onSessionApproval() {
    if (m_session.meta.id.isEmpty() || m_session.pendingApproval.isEmpty()) return;
    const QString approvalId =
        m_session.pendingApproval.value(QStringLiteral("approvalId")).toString();
    AgentSessionLog::append(m_session.meta.id, QStringLiteral("approval"),
                            QStringLiteral("decided approvalId=%1 approved=session").arg(approvalId));
    m_session.pendingApproval = {};
    flushSave(true);
    hidePageApproval();
    m_taskLedger->onApprovalResolved(true);
    m_loop->resolveSessionApproval();
}

void AgentController::onApproval(bool approved) {
    if (m_session.meta.id.isEmpty() || m_session.pendingApproval.isEmpty()) return;
    // 写游戏目录的那几个工具先过一道权限闸：写不进去的存，先问用户要一次管理员授权，
    // 拿到了再放行这张卡。不这么做的话，修文件会在 96 个文件全部失败之后才报错，
    // 而且报的还是「网络错误」—— 用户与模型都无从下手（见 docs/features/AGENT.md）。
    if (approved) {
        const QString root = elevationRootForApproval(m_session.pendingApproval);
        if (!root.isEmpty() && !Elevation::writable(root)) {
            ensureGameRootWritable(root, [this](bool granted) { commitApproval(granted); });
            return;
        }
    }
    commitApproval(approved);
}

QString AgentController::elevationRootForApproval(const QJsonObject &request) const {
    const QString tool =
        AgentToolRegistry::internalName(request.value(QStringLiteral("tool")).toString());
    // 这几个工具写的是游戏目录那一层：`versions/`（版本目录 / 实例）与所有实例共用的
    // `libraries/`、`assets/`。其它审批（工作区写入、配置、模组）不预检。
    if (tool == QLatin1String("instance.repairCore") || tool == QLatin1String("loader.install") ||
        tool == QLatin1String("loader.attach") || tool == QLatin1String("play.install")) {
        return AppPaths::minecraftDir();
    }
    return {};
}

void AgentController::ensureGameRootWritable(const QString &root, std::function<void(bool)> done) {
    const QString shown = QDir::toNativeSeparators(root);
    if (Elevation::writable(root)) {
        if (done) done(true);
        return;
    }
    if (!Elevation::supportsAcl(root)) {
        // 非 NTFS（exFAT / FAT32 / 网络盘）：改权跟没有意义。这里**不去**提权重启：新进程会
        // 撞上当前进程持有的目录锁，而目录锁必须在拉起新进程之前手动释放，那一步不在这一层。
        // 给两个真的能走的路，比一个按下去只会弹错的路强。
        InlineMessage::warning(
            m_overlay,
            QCoreApplication::translate("AgentController", "需要管理员权限"),
            QCoreApplication::translate(
                "AgentController",
                "「%1」当前无法写入，且所在磁盘不支持为单个文件夹授权。\n"
                "可将游戏目录改到本机 NTFS 磁盘上的文件夹，或关闭启动器后以管理员身份重新运行。")
                .arg(shown));
        AgentSessionLog::append(m_session.meta.id, QStringLiteral("elevation"),
                                QStringLiteral("unsupported-volume root=%1").arg(shown));
        if (done) done(false);
        return;
    }
    const int choice = InlineMessage::ask(
        m_overlay, MessageKind::Question,
        QCoreApplication::translate("AgentController", "需要管理员权限"),
        QCoreApplication::translate(
            "AgentController",
            "「%1」当前仅有读取权限，启动器无法创建目录或写入文件。\n"
            "选择「授予」后，Windows 会显示一次管理员确认，授权将写入该文件夹的权限设置并长期有效。")
            .arg(shown),
        QStringList{QCoreApplication::translate("AgentController", "授予"),
                    QCoreApplication::translate("AgentController", "取消")},
        1);
    if (choice != 0) {
        AgentSessionLog::append(m_session.meta.id, QStringLiteral("elevation"),
                                QStringLiteral("declined root=%1").arg(shown));
        if (done) done(false);
        return;
    }
    m_pendingElevation.root = root;
    m_pendingElevation.sessionId = m_session.meta.id;
    m_elevationDone = std::move(done);
    AgentSessionLog::append(m_session.meta.id, QStringLiteral("elevation"),
                            QStringLiteral("requested root=%1").arg(shown));
    // UAC 本身是系统模态框，但授权进程可能要扫一遍大树：放到后台线程，界面照常响应。
    // #498：线程里不再裸捕获 this —— 关窗时控制器已经销毁，靠 QPointer 守卫直接收手。
    const QPointer<AgentController> self(this);
    auto *worker = QThread::create([self, root] {
        QString problem;
        const bool granted = Elevation::grantWriteAcl(root, &problem);
        if (self.isNull()) return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, granted, problem] {
                if (self.isNull()) return;
                self->continueAfterElevation(granted, problem);
            },
            Qt::QueuedConnection);
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

void AgentController::continueAfterElevation(bool granted, const QString &problem) {
    if (m_shuttingDown) return;
    const QString shown = QDir::toNativeSeparators(m_pendingElevation.root);
    // 日志归发起授权的那个会话：UAC 弹着的时候用户可能已经切到别的会话去了。
    const QString sessionId = m_pendingElevation.sessionId;
    m_pendingElevation = {};
    std::function<void(bool)> done = std::move(m_elevationDone);
    m_elevationDone = nullptr;
    AgentSessionLog::append(
        sessionId, QStringLiteral("elevation"),
        granted ? QStringLiteral("granted root=%1").arg(shown)
                : QStringLiteral("failed root=%1 problem=%2").arg(shown, problem.left(200)));
    if (m_page != nullptr && !granted && !problem.isEmpty()) m_page->showNotice(problem);
    if (done) done(granted);
}

void AgentController::flushElevationRetry() {
    if (m_pendingElevationRetry.isEmpty() || m_loop == nullptr || m_loop->busy()) return;
    const QString text = std::exchange(m_pendingElevationRetry, QString());
    onSend(text, {});
}

void AgentController::commitApproval(bool approved) {
    if (m_session.meta.id.isEmpty() || m_session.pendingApproval.isEmpty()) return;
    const QString approvalId =
        m_session.pendingApproval.value(QStringLiteral("approvalId")).toString();
    AgentSessionLog::append(m_session.meta.id, QStringLiteral("approval"),
                            QStringLiteral("decided approvalId=%1 approved=%2")
                                .arg(approvalId, approved ? QStringLiteral("yes")
                                                          : QStringLiteral("no")));
    m_session.pendingApproval = {};
    flushSave(true);
    hidePageApproval();
    m_taskLedger->onApprovalResolved(approved);
    m_loop->resolveApproval(approved);
}

bool AgentController::cancelTask(Tasks::TaskId id) {
    if (!m_taskLedger->cancelFromTaskCenter(id)) return false;
    onStop();
    return true;
}

bool AgentController::openTaskSession(Tasks::TaskId id, bool notifyMissing) {
    const QString sessionId = m_taskLedger->sessionFor(id);
    if (!sessionId.isEmpty() && sessionId == m_session.meta.id) return true;
    QList<AgentSessionMeta> metas;
    if (!sessionId.isEmpty()) m_store.list(&metas, nullptr);
    const bool exists = std::any_of(metas.cbegin(), metas.cend(), [&](const AgentSessionMeta &meta) {
        return meta.id == sessionId && meta.deletionState == QLatin1String("none");
    });
    if (!exists) {
        if (notifyMissing) InlineMessage::information(m_overlay, tr("会话不存在"), tr("该会话已删除。"));
        return false;
    }
    selectSession(sessionId);
    refreshSessions();
    return m_session.meta.id == sessionId;
}

void AgentController::onPageHidden() {
    // #317 E6：回合在跑时在 HUD 与完整界面或各页签之间切换，不再打断正在进行的回合。
}

void AgentController::onPageShown() { updateInstanceChip(); }

void AgentController::setDeleteInstanceHandler(DeleteInstanceHandler handler) {
    m_deleteInstanceHandler = std::move(handler);
}

namespace {

QString undoLabelForKind(AgentApprovalPolicy::UndoKind kind) {
    using AgentApprovalPolicy::UndoKind;
    switch (kind) {
    case UndoKind::BackupRestore:
    case UndoKind::LoaderRollback:
        return QCoreApplication::translate("AgentController", "还原");
    case UndoKind::DiscardLoaderDir:
        return QCoreApplication::translate("AgentController", "撤销安装");
    case UndoKind::DeleteInstance:
        return QCoreApplication::translate("AgentController", "删除此实例");
    case UndoKind::None:
        return QString();
    }
    return QString();
}

AgentView::AutoExecutedCard viewAutoExecutedCard(const QJsonObject &entry) {
    const auto record = AgentApprovalPolicy::AutoExecutedRecord::fromJson(entry);
    AgentView::AutoExecutedCard card;
    card.id = record.id;
    card.toolName = record.toolName;
    card.displayName = record.displayName.isEmpty() ? record.toolName : record.displayName;
    card.summary = record.summary;
    card.undoLabel = undoLabelForKind(record.undoKind);
    card.canUndo = record.canUndo();
    card.undone = entry.value(QStringLiteral("undone")).toBool();
    card.errorText = entry.value(QStringLiteral("undoError")).toString();
    card.afterMessageId = entry.value(QStringLiteral("afterMessageId")).toString();
    return card;
}

}  // namespace

void AgentController::recordAutoExecutedForTest(
    const AgentApprovalPolicy::AutoExecutedRecord &record) {
    recordAutoExecuted(record);
}

void AgentController::recordAutoExecuted(const AgentApprovalPolicy::AutoExecutedRecord &record) {
    AgentApprovalPolicy::AutoExecutedRecord stored = record;
    if (stored.id.isEmpty()) stored.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (stored.sessionId.isEmpty()) stored.sessionId = m_session.meta.id;
    if (stored.instanceId.isEmpty()) stored.instanceId = m_session.meta.instanceLock.clientId();
    if (!stored.executedAt.isValid()) stored.executedAt = QDateTime::currentDateTimeUtc();

    QJsonObject entry = stored.toJson();
    entry.insert(QStringLiteral("undone"), false);
    entry.insert(QStringLiteral("undoError"), QString());
    QString afterMsgId = anchorForToolCall(m_session.messages, stored.id);
    if (afterMsgId.isEmpty()) afterMsgId = latestVisibleMessageId(m_session.messages);
    if (!afterMsgId.isEmpty()) entry.insert(QStringLiteral("afterMessageId"), afterMsgId);

    bool replaced = false;
    for (int i = 0; i < m_session.autoExecuted.size(); ++i) {
        const QJsonObject existing = m_session.autoExecuted.at(i).toObject();
        if (existing.value(QStringLiteral("id")).toString() == stored.id) {
            if (afterMsgId.isEmpty() && existing.contains(QStringLiteral("afterMessageId"))) {
                entry.insert(QStringLiteral("afterMessageId"),
                             existing.value(QStringLiteral("afterMessageId")).toString());
            }
            m_session.autoExecuted[i] = entry;
            replaced = true;
            break;
        }
    }
    if (!replaced) m_session.autoExecuted.append(entry);
    if (!m_session.meta.id.isEmpty()) flushSave(false);

    if (m_page != nullptr) {
        m_page->upsertAutoExecutedCard(viewAutoExecutedCard(entry));
    }

    AgentSessionLog::append(
        m_session.meta.id, QStringLiteral("full-access"),
        QStringLiteral("auto-executed id=%1 tool=%2 undo=%3")
            .arg(stored.id, stored.toolName,
                 AgentApprovalPolicy::AutoExecutedRecord::undoKindKey(stored.undoKind)));
    emit autoExecuted(stored);
}

QList<AgentView::AutoExecutedCard> AgentController::autoExecutedCardsFromSession() const {
    QList<AgentView::AutoExecutedCard> cards;
    cards.reserve(m_session.autoExecuted.size());
    for (const QJsonValue &value : m_session.autoExecuted) {
        if (!value.isObject()) continue;
        AgentView::AutoExecutedCard card = viewAutoExecutedCard(value.toObject());
        if (card.afterMessageId.isEmpty()) {
            card.afterMessageId = anchorForToolCall(m_session.messages, card.id);
        }
        if (!card.id.isEmpty()) cards.append(card);
    }
    return cards;
}

void AgentController::onAutoExecutedUndo(const QString &recordId) {
    int index = -1;
    for (int i = 0; i < m_session.autoExecuted.size(); ++i) {
        if (m_session.autoExecuted.at(i).toObject().value(QStringLiteral("id")).toString() ==
            recordId) {
            index = i;
            break;
        }
    }
    if (index < 0) return;

    QJsonObject entry = m_session.autoExecuted.at(index).toObject();
    if (entry.value(QStringLiteral("undone")).toBool()) return;

    const auto record = AgentApprovalPolicy::AutoExecutedRecord::fromJson(entry);
    if (!record.canUndo()) return;

    bool ok = false;
    bool cancelled = false;
    QString problem;

    using AgentApprovalPolicy::UndoKind;
    switch (record.undoKind) {
    case UndoKind::BackupRestore: {
        const QString backupId = record.undoHandle.value(QStringLiteral("backupId")).toString();
        if (m_launcherHost == nullptr) {
            problem = QCoreApplication::translate("AgentController", "备份恢复入口不可用。");
        } else if (backupId.isEmpty()) {
            problem = QCoreApplication::translate("AgentController", "缺少可还原的备份编号。");
        } else {
            QString preRestoreBackupId;
            QStringList skippedSettings;
            QStringList keptModified;
            const QString sessionId =
                record.sessionId.isEmpty() ? m_session.meta.id : record.sessionId;
            ok = m_launcherHost->restoreBackup(sessionId, backupId, &preRestoreBackupId, &problem,
                                               &skippedSettings, &keptModified);
            if (!ok && problem.isEmpty()) {
                problem = QCoreApplication::translate("AgentController", "还原备份失败。");
            }
        }
        break;
    }
    case UndoKind::LoaderRollback: {
        const QString txRecordId = record.undoHandle.value(QStringLiteral("recordId")).toString();
        if (txRecordId.isEmpty()) {
            problem = QCoreApplication::translate("AgentController", "缺少加载器快照记录。");
        } else {
            bool alreadyMatches = false;
            ok = AgentLoaderTransaction::restore(txRecordId, &alreadyMatches, &problem);
            if (ok) {
                AgentLoaderTransaction::setState(
                    txRecordId, QStringLiteral("rolled_back"),
                    QStringLiteral("undone from auto-executed card"), nullptr);
                // 盘上那几份换回去了：宿主的 json / meta 缓存要丢掉。
                if (m_launcherHost != nullptr) {
                    const AgentLoaderTransaction::Record restored =
                        AgentLoaderTransaction::load(txRecordId);
                    if (!restored.instanceId.isEmpty()) {
                        m_launcherHost->invalidateVersionCache(restored.instanceId);
                    }
                }
            } else if (problem.isEmpty()) {
                problem = QCoreApplication::translate("AgentController", "还原加载器配置失败。");
            }
        }
        break;
    }
    case UndoKind::DiscardLoaderDir: {
        const QString targetVersionId =
            record.undoHandle.value(QStringLiteral("targetVersionId")).toString();
        if (targetVersionId.isEmpty()) {
            problem = QCoreApplication::translate("AgentController", "缺少要撤销的加载器目录。");
        } else {
            QString removed;
            ok = AgentLoaderInstall::discardHalfInstalled(targetVersionId, &removed);
            if (!ok) {
                problem = QCoreApplication::translate(
                    "AgentController", "无法撤销安装：目标加载器目录不存在或已变更。");
            }
        }
        break;
    }
    case UndoKind::DeleteInstance: {
        const QString instanceName =
            record.undoHandle.value(QStringLiteral("instanceName")).toString();
        if (instanceName.isEmpty()) {
            problem = QCoreApplication::translate("AgentController", "缺少要删除的实例名称。");
        } else if (!m_deleteInstanceHandler) {
            problem = QCoreApplication::translate("AgentController", "实例删除入口不可用。");
        } else {
            // 走启动器现有的 confirmDeleteInstance（含确认框与占用闸）；用户取消时不视为错误。
            ok = m_deleteInstanceHandler(instanceName);
            if (!ok) cancelled = true;
        }
        break;
    }
    case UndoKind::None:
        return;
    }

    if (ok) {
        entry.insert(QStringLiteral("undone"), true);
        entry.insert(QStringLiteral("undoError"), QString());
    } else if (!cancelled) {
        entry.insert(QStringLiteral("undoError"), problem);
    } else {
        entry.insert(QStringLiteral("undoError"), QString());
    }
    m_session.autoExecuted[index] = entry;
    if (!m_session.meta.id.isEmpty()) flushSave(false);
    if (m_page != nullptr) m_page->upsertAutoExecutedCard(viewAutoExecutedCard(entry));

    AgentSessionLog::append(
        m_session.meta.id, QStringLiteral("full-access"),
        QStringLiteral("undo id=%1 kind=%2 result=%3")
            .arg(recordId,
                 AgentApprovalPolicy::AutoExecutedRecord::undoKindKey(record.undoKind),
                 ok ? QStringLiteral("ok")
                    : (cancelled ? QStringLiteral("cancelled") : QStringLiteral("error"))));
}
