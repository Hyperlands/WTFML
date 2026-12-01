/**
 * @file AgentController.cpp
 * @brief 智能体页的接线与状态流转（见 .hpp）。
 */

#include "AgentController.hpp"
#include <QCoreApplication>

#include "agent/AgentPaths.hpp"
#include "util/AppPaths.hpp"
#include "agent/AgentProviderAdapters.hpp"
#include "agent/AgentRedaction.hpp"
#include "agent/AgentSecretStore.hpp"
#include "agent/AgentContextBuilder.hpp"
#include "agent/AgentSessionLog.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentLaunchHost.hpp"
#include "agent/AgentTestLaunchToolEngine.hpp"
#include "agent/AgentRepairHost.hpp"
#include "agent/AgentModHost.hpp"
#include "agent/AgentModToolEngine.hpp"
#include "agent/AgentPlayHost.hpp"
#include "agent/AgentPlayToolEngine.hpp"
#include "agent/AgentRepairToolEngine.hpp"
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
#include <QSettings>
#include <QTimer>
#include <QUrl>
#include <QUuid>


namespace {

AgentView::MessageStatus viewStatus(Agent::MessageStatus status) {
    switch (status) {
    case Agent::MessageStatus::Streaming: return AgentView::MessageStatus::Streaming;
    case Agent::MessageStatus::Interrupted: return AgentView::MessageStatus::Interrupted;
    case Agent::MessageStatus::Error: return AgentView::MessageStatus::Error;
    case Agent::MessageStatus::ToolPending: return AgentView::MessageStatus::ToolPending;
    case Agent::MessageStatus::AwaitingApproval: return AgentView::MessageStatus::AwaitingApproval;
    case Agent::MessageStatus::Complete: break;
    }
    return AgentView::MessageStatus::Complete;
}

AgentView::Message viewMessage(const Agent::Message &message) {
    AgentView::Message view;
    view.id = message.id;
    view.user = message.role == Agent::Role::User;
    view.content = message.content;
    view.reasoning = message.reasoning;
    view.status = viewStatus(message.status);
    view.errorText = message.errorText;
    return view;
}

QList<AgentView::Message> viewMessages(const QList<Agent::Message> &messages) {
    QList<AgentView::Message> views;
    views.reserve(messages.size());
    for (const Agent::Message &message : messages) {
        if (message.role == Agent::Role::Tool) continue;  // 工具结果用 tool card 呈现
        views.append(viewMessage(message));
    }
    return views;
}

AgentView::SessionMeta viewMeta(const AgentSessionMeta &meta) {
    AgentView::SessionMeta view;
    view.id = meta.id;
    view.title = meta.title;
    view.updatedAt = meta.updatedAt;
    view.pinned = meta.pinned;
    view.encrypted = meta.encrypted;
    view.corrupt = meta.corrupt;
    return view;
}

QList<AgentView::SessionMeta> viewMetas(const QList<AgentSessionMeta> &metas) {
    QList<AgentView::SessionMeta> views;
    views.reserve(metas.size());
    for (const AgentSessionMeta &meta : metas) views.append(viewMeta(meta));
    return views;
}

AgentView::ProviderDraft viewProfile(const AgentProviderProfile &profile) {
    AgentView::ProviderDraft draft;
    draft.id = profile.id;
    draft.name = profile.name;
    draft.baseUrl = profile.baseUrl;
    draft.model = profile.model;
    draft.contextWindow = profile.contextWindow;
    draft.maxOutput = profile.maxOutput;
    draft.temperature = profile.temperature;
    draft.timeoutSec = profile.timeoutSec;
    draft.providerId = profile.providerId;
    draft.reasoningEffort = profile.reasoningEffort;
    draft.authMode = profile.authMode;
    draft.stream = profile.stream;
    draft.maxTokensField = profile.maxTokensField;
    draft.systemRole = profile.systemRole;
    draft.reasoningEcho = profile.reasoningEcho;
    draft.sendTemperature = profile.sendTemperature;
    draft.sendToolChoice = profile.sendToolChoice;
    return draft;
}

AgentProviderProfile coreProfile(const AgentView::ProviderDraft &draft) {
    AgentProviderProfile profile;
    profile.id = draft.id;
    profile.name = draft.name;
    profile.baseUrl = draft.baseUrl;
    profile.model = draft.model;
    profile.contextWindow = draft.contextWindow;
    profile.maxOutput = draft.maxOutput;
    profile.temperature = draft.temperature;
    profile.timeoutSec = draft.timeoutSec;
    profile.providerId = draft.providerId;
    profile.reasoningEffort = draft.reasoningEffort;
    profile.authMode = draft.authMode;
    profile.stream = draft.stream;
    profile.maxTokensField = draft.maxTokensField;
    profile.systemRole = draft.systemRole;
    profile.reasoningEcho = draft.reasoningEcho;
    profile.sendTemperature = draft.sendTemperature;
    profile.sendToolChoice = draft.sendToolChoice;
    // 本机 / 云端不再由用户设：按接口地址的主机推断后写进配置，旧配置不用迁移。
    bool loopback = false;
    AgentProviderAdapters::validateBaseUrl(profile.baseUrl, &loopback);
    profile.deployment = loopback ? QStringLiteral("local") : QStringLiteral("cloud");
    profile.localHttpAllowed = loopback;
    return profile;
}

/// 会话里记着的模式若不存在或提示词资源不可用（打包漏文件/编码坏），退回自由对话；
/// 自由对话自己也坏时返回同一个坏技能，由 onSend 拦住并报错。
AgentSkill usableSkill(const QString &id) {
    AgentSkill skill = AgentSkillRegistry::find(id);
    if (skill.id.isEmpty() || !skill.promptAvailable()) {
        skill = AgentSkillRegistry::find(QStringLiteral("general"));
    }
    return skill;
}

/// 工具卡的标题：用注册表里的显示名（已按界面语言翻译）；MCP 等外部工具没有登记，保留原名。
QString toolCardTitle(const QString &wireName) {
    const AgentToolSpec spec = AgentToolRegistry::find(wireName);
    return spec.displayName.isEmpty() ? wireName : spec.displayName;
}

/// 内嵌提示词/知识文件坏了：细节只写日志，界面上只给一句兜底文案（§13.3 的“提示词不可用”）。
void logPromptProblem(const AgentSkill &skill) {
    if (!skill.promptProblem.isEmpty()) {
        qWarning("agent skill '%s' prompt unavailable: %s", qPrintable(skill.id),
                 qPrintable(skill.promptProblem));
    }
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
    m_loop = new AgentLoop(m_client, this);
    m_taskLedger = new AgentTaskLedger(&m_workflow, this);
    m_taskLedger->setContextProvider([this] {
        AgentTaskLedger::Context context{m_session.meta.id, m_session.meta.instanceLock.id,
                                         m_session.meta.instanceLock.name};
        context.hudSession = isHudSession();
        return context;
    });
    m_taskLedger->attach(m_loop);
    m_toolEngine = new AgentFileToolEngine(
        &m_files, &m_artifacts, [this](QString *problem) { return toolContext(problem); });
    m_toolEngine->setStrictEgress(AgentSettings::strictEgress());
    // Stage 2：文件工具 + 启动器工具 + 工作流工具合成一个引擎交给 Loop。技能白名单与
    // “写步骤必须在已批准计划里”这两道闸在复合层，子引擎不知道当前是哪个模式。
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
    m_workflowEngine = new AgentWorkflowEngine(&m_workflow);
    // Stage 2A：MCP。确认闸在 McpTrustStore，生命周期在 McpManager；这里的引擎只管
    // 逐次审批与异步交付。配置读不出来就当作没有服务器，不阻断其它功能。
    QString mcpProblem;
    m_mcpManager = new McpManager(&m_mcpStore, this);
    if (!m_mcpManager->reload(&mcpProblem) && m_page != nullptr) {
        m_page->showNotice(QCoreApplication::translate("AgentController", "MCP 配置读取失败：%1").arg(mcpProblem));
    }
    m_mcpTools = new AgentMcpToolEngine(
        m_mcpManager, [this](QString *problem) { return toolContext(problem); }, this);
    // Stage 3：联网与固定诊断命令。联网工具强制直连 + pinned-IP；诊断命令默认关闭。
    m_webTransport = new QtAgentWebTransport(this);
    m_webTools = new AgentWebTools(
        m_webTransport, [this](QString *problem) { return toolContext(problem); }, this);
    m_commandTools = new AgentCommandTools(
        [this](QString *problem) { return toolContext(problem); }, this);
    // 「启动游戏」（HUD 的 play 技能）：7 个工具只认宿主那张表，宿主由主窗口事后接上
    // （`setPlayHost()`）。不接上时工具调用一律回「宿主未接入」，不会偷偷降级。
    m_playTools = new AgentPlayToolEngine(nullptr);
    m_compositeEngine = new AgentCompositeToolEngine;
    m_compositeEngine->addEngine(m_toolEngine);
    m_compositeEngine->addEngine(m_launcherTools);
    m_compositeEngine->addEngine(m_testLaunchTools);
    m_compositeEngine->addEngine(m_repairTools);
    m_compositeEngine->addEngine(m_modTools);
    m_compositeEngine->addEngine(m_workflowEngine);
    m_compositeEngine->addEngine(m_mcpTools);
    m_compositeEngine->addEngine(m_webTools);
    m_compositeEngine->addEngine(m_commandTools);
    m_compositeEngine->addEngine(m_playTools);
    m_compositeEngine->setWorkflow(&m_workflow);
    // Stage 5.7：Auto-safe 事务授权（默认关闭，不随会话记忆）。
    m_compositeEngine->setAutoSafe(&m_autoSafe);
    syncAutoSafeContext();
    // 模型 → 执行控制器 → 复合引擎 → 各工具。状态机、参数校验、预算、去重都在中间这一层。
    m_execution = new AgentExecutionController();
    m_execution->setEngine(m_compositeEngine);
    m_execution->setWorkflow(&m_workflow);
    m_loop->setToolEngine(m_execution);
    m_saveTimer = new QTimer(this);
    m_saveTimer->setSingleShot(true);
    m_saveTimer->setInterval(2000);
    connect(m_saveTimer, &QTimer::timeout, this, [this] {
        if (m_savePending) flushSave(false);
    });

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
    if (m_profile.id.isEmpty()) {
        m_profile.id = QStringLiteral("default");
        m_profile.name = QCoreApplication::translate("AgentController", "默认模型服务");
        m_profile.baseUrl = QStringLiteral("https://api.openai.com/v1");
        m_profile.model = QStringLiteral("gpt-4o-mini");
    }

    wirePage();
    connect(m_loop, &AgentLoop::stateChanged, this, [this](AgentLoop::State state) {
        const bool busy = state == AgentLoop::State::Preparing ||
                          state == AgentLoop::State::Requesting;
        setPageStreaming(busy);
        if (busy) refreshApiState();
    });
    connect(m_loop, &AgentLoop::assistantUpdated, this,
            [this](const Agent::Message &message) { upsertAssistant(message); });
    connect(m_loop, &AgentLoop::turnFinished, this, [this](const Agent::Message &message) {
        upsertAssistant(message);
        m_session.pendingApproval = {};
        m_saveTimer->stop();
        flushSave(true);
        if (m_page != nullptr) {
            setPageStreaming(false);
            hidePageApproval();
            // 出错的那句已经在消息行上（带「重试」），不再弹居中提示条重复一遍；
            // 只有这条消息没 id、进不了消息列（upsertAssistant 直接丢）时才用提示条兜底。
            if (message.id.isEmpty() && !message.errorText.isEmpty()) m_page->showNotice(message.errorText);
        }
        refreshSessions();
    });
    connect(m_loop, &AgentLoop::compacted, this, [this](const QString &summary) {
        // 摘要存进会话：重启后继续用，不重复压缩。
        m_session.summary = AgentContextCompactor::State{
                                summary,
                                m_session.messages.isEmpty() ? QString()
                                                             : m_session.messages.constLast().id,
                                m_session.summary.value(QStringLiteral("compactCount")).toInt() + 1,
                                QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}
                                .toJson();
        if (m_page != nullptr) {
            m_page->showNotice(QCoreApplication::translate(
                "AgentController", "早先的对话已压缩为摘要。"));
        }
        refreshCompactionHint();
        scheduleSave();
    });
    connect(m_loop, &AgentLoop::compactionRequired, this, [this] {
        if (m_page != nullptr) {
            m_page->showNotice(QCoreApplication::translate(
                "AgentController", "上下文已超出模型上限，请新建会话。"));
        }
    });
    connect(m_loop, &AgentLoop::turnFailed, this, [this](const Agent::Error &error) {
        m_session.pendingApproval = {};
        if (m_page != nullptr) {
            setPageStreaming(false);
            hidePageApproval();
            m_page->showNotice(error.message);
        }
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
            scheduleSave();
        }
    });
    connect(m_loop, &AgentLoop::toolCallStarted, this, [this](const Agent::ToolCall &call) {
        // 单会话工具调用上限按会话累计（跨回合、跨重启），落进会话元数据。
        m_session.meta.toolCalls += 1;
        scheduleSave();
        if (m_page == nullptr) return;
        AgentView::ToolCard card;
        card.id = call.id;
        card.title = toolCardTitle(call.name);
        card.summary = QCoreApplication::translate("AgentController", "参数已接收");
        card.detail = QString::fromUtf8(
            QJsonDocument(call.arguments).toJson(QJsonDocument::Indented));
        card.status = AgentView::ToolCardStatus::Running;
        upsertPageToolCard(card);
    });
    connect(m_loop, &AgentLoop::toolCallFinished, this,
            [this](const Agent::ToolCall &call, const AgentToolResult &result) {
                if (m_page == nullptr) return;
                if (result.data.value(QStringLiteral("autoReadNotice")).toBool(false)) {
                    const QString host = QUrl(m_profile.baseUrl).host();
                    if (m_autoNoticeShownFor != host) {
                        m_autoNoticeShownFor = host;
                        m_page->showNotice(
                            QCoreApplication::translate("AgentController", "自动读取的以下日志或元数据可能发送给当前模型服务：%1")
                                .arg(host));
                    }
                }
                AgentView::ToolCard card;
                card.id = call.id;
                card.title = toolCardTitle(call.name);
                card.summary = result.summary;
                card.detail = QString::fromUtf8(
                    QJsonDocument(result.data).toJson(QJsonDocument::Indented));
                card.status = result.status == AgentToolResult::Status::Ok
                                  ? AgentView::ToolCardStatus::Done
                                  : AgentView::ToolCardStatus::Error;
                upsertPageToolCard(card);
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
                flushSave(true);
                showPageApproval(m_session.pendingApproval);
            });

    loadInitialSession();
    refreshApiState();
}

AgentController::~AgentController() { shutdown(); }

void AgentController::wirePage() {
    if (m_page == nullptr) return;
    connect(m_page, &AgentPage::newSessionRequested, this, &AgentController::onNewSession);
    connect(m_page, &AgentPage::sessionSelected, this, &AgentController::selectSession);
    connect(m_page, &AgentPage::sendRequested, this, &AgentController::onSend);
    connect(m_page, &AgentPage::stopRequested, this, &AgentController::onStop);
    connect(m_page, &AgentPage::settingsRequested, this, &AgentController::openSettings);
    connect(m_page, &AgentPage::retryRequested, this, &AgentController::onRetry);
    connect(m_page, &AgentPage::sessionRenameRequested, this, &AgentController::onRename);
    connect(m_page, &AgentPage::sessionPinRequested, this, &AgentController::onPin);
    connect(m_page, &AgentPage::sessionDeleteRequested, this, &AgentController::onDelete);
    connect(m_page, &AgentPage::encryptToggled, this, &AgentController::onEncryptToggled);
    connect(m_page, &AgentPage::approvalAllowed, this, [this](const QString &) { onApproval(true); });
    connect(m_page, &AgentPage::approvalDenied, this, [this](const QString &) { onApproval(false); });
    connect(m_page, &AgentPage::approvalSessionAllowed, this, [this](const QString &) {
        onSessionApproval();
    });
    connect(m_page, &AgentPage::instanceChipRequested, this, &AgentController::onInstanceMenuRequested);
    connect(m_page, &AgentPage::instanceChosen, this, &AgentController::onInstanceChosen);
    connect(m_page, &AgentPage::sessionExportRequested, this, &AgentController::onExport);
    connect(m_page, &AgentPage::skillChosen, this, &AgentController::onSkillChosen);
    connect(m_page, &AgentPage::autoSafeToggled, this, &AgentController::onAutoSafeToggled);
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
                refreshCompactionHint();
            });
    // 每条工具结果都进这一行的会话日志：诊断"卡住/等很久/id 对不上"时先看这里。
    connect(m_loop, &AgentLoop::toolCallStarted, this,
            [this](const Agent::ToolCall &call) {
                AgentSessionLog::append(
                    m_session.meta.id, QStringLiteral("tool"),
                    QStringLiteral("start id=%1 name=%2 args=%3")
                        .arg(call.id, AgentToolRegistry::internalName(call.name),
                             QString::fromUtf8(QJsonDocument(call.arguments)
                                                   .toJson(QJsonDocument::Compact))
                                 .left(400)));
            });
    connect(m_loop, &AgentLoop::toolCallFinished, this,
            [this](const Agent::ToolCall &call, const AgentToolResult &result) {
                refreshExecutionUi();
                const QString tool = AgentToolRegistry::internalName(call.name);
                AgentSessionLog::append(
                    m_session.meta.id, QStringLiteral("tool"),
                    QStringLiteral("done id=%1 name=%2 status=%3 summary=%4")
                        .arg(call.id, tool,
                             result.status == AgentToolResult::Status::Ok
                                 ? QStringLiteral("ok")
                                 : AgentToolResult::Status::Pending == result.status
                                       ? QStringLiteral("pending")
                                       : QStringLiteral("error"),
                             result.summary.left(300)));
                if (tool == QStringLiteral("repair.begin") &&
                    result.status == AgentToolResult::Status::Ok && m_autoSafeUserOn) {
                    if (m_page != nullptr) {
                        m_page->showNotice(
                            QCoreApplication::translate("AgentController",
                                                        "Auto-safe 已绑定事务 %1：写入与启动都不再逐步确认。")  // i18n-ignore
                                .arg(result.data.value(QStringLiteral("transactionId")).toString()));
                    }
                    refreshAutoSafeUi();
                }
                if (tool == QStringLiteral("repair.finish")) {
                    const QJsonObject audit =
                        result.data.value(QStringLiteral("autoSafeAudit")).toObject();
                    if (m_autoSafeUserOn || !audit.isEmpty()) {
                        m_autoSafeUserOn = false;
                        m_repairTools->setAutoSafe(false);
                        if (m_page != nullptr) {
                            m_page->setAutoSafeEnabled(false);
                            m_page->showNotice(
                                audit.contains(QStringLiteral("path"))
                                    ? QCoreApplication::translate(
                                          "AgentController",
                                          "事务结束：Auto-safe 审计已写入 %1（%2 次启动）。")  // i18n-ignore
                                          .arg(audit.value(QStringLiteral("path")).toString())
                                          .arg(audit.value(QStringLiteral("launches")).toInt())
                                    : QCoreApplication::translate(
                                          "AgentController", "事务已结束，Auto-safe 关闭。"));  // i18n-ignore
                        }
                        refreshAutoSafeUi();
                    }
                }
            });
}

void AgentController::shutdown() {
    if (m_shuttingDown) return;
    m_shuttingDown = true;
    if (m_saveTimer != nullptr) m_saveTimer->stop();
    if (m_loop != nullptr && m_loop->busy()) {
        m_loop->cancel();
    }
    if (!m_session.meta.id.isEmpty()) {
        m_store.save(m_session, false, nullptr);
    }
    if (m_settingsPage != nullptr) {
        m_settingsPage->close();
    }
    stopMcpServers();
    if (m_toolEngine != nullptr) {
        m_toolEngine->cancelPending();
        if (m_loop != nullptr) m_loop->setToolEngine(nullptr);
        delete m_execution;
        m_execution = nullptr;
        delete m_compositeEngine;
        m_compositeEngine = nullptr;
        delete m_launcherTools;
        m_launcherTools = nullptr;
        delete m_workflowEngine;
        m_workflowEngine = nullptr;
        delete m_mcpTools;
        m_mcpTools = nullptr;
        delete m_webTools;
        m_webTools = nullptr;
        delete m_commandTools;
        m_commandTools = nullptr;
        delete m_playTools;
        m_playTools = nullptr;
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
    m_loop->setClient(client);
}

void AgentController::applyProfileForTest(const AgentProviderProfile &profile,
                                          const QString &apiKey) {
    m_profile = profile;
    m_testApiKey = apiKey;
    refreshApiState();
}

QString AgentController::currentApiKey() const {
    if (!m_testApiKey.isEmpty()) return m_testApiKey;
    if (m_profile.id.isEmpty()) return {};
    return AgentSecretStore::read(m_profile.id).secret;
}

void AgentController::refreshApiState() {
    QString status;
    if (!m_profile.isValid()) {
        m_configured = false;
        status = QCoreApplication::translate("AgentController", "API 未配置");
    } else {
        QString problem;
        const bool valid = AgentProviderAdapters::validateProfile(m_profile, &problem);
        const QString key = currentApiKey();
        const bool keyOk = !key.isEmpty() || m_profile.authMode == QLatin1String("none");
        m_configured = valid && keyOk;
        if (!valid) {
            status = QCoreApplication::translate("AgentController", "配置无效：%1").arg(problem);
        } else if (!keyOk) {
            status = QCoreApplication::translate("AgentController", "API 未配置（缺少 API Key）");
        } else if (m_profile.authMode == QLatin1String("none")) {
            status = QCoreApplication::translate("AgentController", "本地服务（无认证）");
        } else {
            status = QCoreApplication::translate("AgentController", "API 已配置");
        }
    }
    if (m_page != nullptr) {
        m_page->setConfigured(m_configured, status);
        const QString modelLabel =
            m_profile.isValid() ? QStringLiteral("%1 · %2").arg(m_profile.name, m_profile.model)
                                : QCoreApplication::translate("AgentController", "未配置模型");
        m_page->setModelLabel(modelLabel);
    }
    emit configuredChanged(m_configured);
}

void AgentController::loadInitialSession() {
    QStringList problems;
    m_store.finalizePendingDeletions(&problems);
    QList<AgentSessionMeta> metas;
    m_store.list(&metas, nullptr);
    if (!problems.isEmpty() && m_page != nullptr) {
        m_page->showNotice(problems.join(QLatin1Char('\n')));
    }
    if (metas.isEmpty()) {
        m_session = {};
        if (m_page != nullptr) {
            m_page->setSessions({});
            m_page->setCurrentSession(QString());
            m_page->showEmptyState(true);
        }
        return;
    }
    if (m_page != nullptr) m_page->setSessions(viewMetas(metas));
    selectSession(metas.constFirst().id);
}

/// 从一条没动过的空「新对话」切走时把它丢掉：「+」复用空会话只管「别再建」，这里管「别攒下」
/// （r104：重启后列表里留了两条空「新对话」）。改过名 / 固定 / 加密 / 关联了实例的都算动过，留着。
/// 认标题一律用 `AgentSessionTitle::isDefault`：这里原来写的是 `QLatin1String("新对话")`，
/// UTF-8 字节被当成 Latin-1，跟盘上读回的标题永远不相等，条件一次都没成立过（r109）。
void AgentController::discardBlankCurrent(const QString &nextId) {
    const AgentSessionMeta &meta = m_session.meta;
    if (meta.id.isEmpty() || meta.id == nextId || !m_session.messages.isEmpty()) return;
    if (meta.pinned || meta.encrypted || meta.instanceLock.isValid() ||
        !AgentSessionTitle::isDefault(meta.title)) {
        return;
    }
    const QString id = meta.id;
    QString problem;
    if (m_store.requestDeletion(id, &problem)) m_store.completeDeletion(id, &problem, nullptr);
    m_session = {};
    m_savePending = false;
    m_saveTimer->stop();
    refreshSessions();
}

void AgentController::refreshSessions() {
    QList<AgentSessionMeta> metas;
    m_store.list(&metas, nullptr);
    if (m_page != nullptr) m_page->setSessions(viewMetas(metas));
}

void AgentController::selectSession(const QString &sessionId) {
    if (sessionId.isEmpty()) return;
    if (m_loop->busy()) {
        m_loop->cancel();
        flushSave(true);
    }
    discardBlankCurrent(sessionId);
    AgentSession loaded;
    QString problem;
    if (!m_store.load(sessionId, &loaded, &problem)) {
        if (m_page != nullptr) m_page->showNotice(problem);
        refreshSessions();
        return;
    }
    m_session = loaded;
    if (!m_session.pendingApproval.isEmpty()) {
        // 重启/切回后旧审批不能自动执行，只能作废并重新请求。
        m_session.pendingApproval = {};
        m_store.save(m_session, false, nullptr);
        if (m_page != nullptr) {
            m_page->showNotice(QCoreApplication::translate("AgentController", "上次未完成的审批已作废；需要重新请求并确认。"));
        }
    }
    m_savePending = false;
    m_saveTimer->stop();
    updateHeader();
    // 会话里记着它上一轮用哪个模式；换会话时工作流从头开始，旧计划不留。
    disableAutoSafe(QStringLiteral("切换会话"));  // i18n-ignore
    m_workflow.setSkill(usableSkill(m_session.meta.skill));
    m_taskLedger->onWorkflowReset();
    if (m_execution != nullptr) m_execution->beginIncident();  // 换会话 = 新的一次故障处置
    // 会话日志文件名 = 会话 id，和 sessions/<id>.json 一一对应。
    AgentSessionLog::begin(m_session.meta.id, m_workflow.skill().id, m_profile.model);
    AgentSessionLog::append(
        m_session.meta.id, QStringLiteral("session"),
        QStringLiteral("open title=%1 messages=%2 toolCalls=%3 instance=%4")
            .arg(m_session.meta.title.left(60))
            .arg(m_session.messages.size())
            .arg(m_session.meta.toolCalls)
            .arg(m_session.meta.instanceLock.id));
    m_lastContextPercent = 0;
    m_pendingCarryOver.clear();
    refreshCompactionHint();
    loadRepairState();
    refreshSkillUi();
}

void AgentController::updateHeader() {
    if (m_page == nullptr) return;
    m_page->setCurrentSession(m_session.meta.id);
    m_page->setTitle(m_session.meta.title);
    m_page->setMessages(viewMessages(m_session.messages));
    m_page->setToolCards(toolCardsFromHistory());
    if (!m_session.pendingApproval.isEmpty()) {
        showPageApproval(m_session.pendingApproval);
    } else {
        hidePageApproval();
    }
    m_page->setEncryptionChecked(m_session.meta.encrypted);
    setPageStreaming(m_loop->busy());
    updateInstanceChip();
}

void AgentController::scheduleSave() {
    m_savePending = true;
    if (m_saveTimer != nullptr && !m_saveTimer->isActive()) m_saveTimer->start();
}

void AgentController::flushSave(bool snapshot) {
    if (m_session.meta.id.isEmpty()) return;
    m_saveTimer->stop();
    m_savePending = false;
    QString problem;
    if (!m_store.save(m_session, snapshot, &problem)) {
        if (m_page != nullptr) m_page->showNotice(problem);
    }
}

void AgentController::upsertAssistant(const Agent::Message &message) {
    if (message.id.isEmpty()) return;
    bool replaced = false;
    for (Agent::Message &existing : m_session.messages) {
        if (existing.id == message.id) {
            existing = message;
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        m_session.messages.append(message);
    }
    upsertPageMessage(viewMessage(message));
    scheduleSave();
}

void AgentController::upsertPageMessage(const AgentView::Message &message) {
    if (m_page != nullptr) m_page->upsertMessage(message);
    if (isHudSession()) emit hudMessage(message);
}

void AgentController::upsertPageToolCard(const AgentView::ToolCard &card) {
    if (m_page != nullptr) m_page->upsertToolCard(card);
    if (!isHudSession()) return;
    // HUD 不画工具卡，只留一行状态（方案 §4.2）：进行中写「<显示名>…」，结束就收起这一行。
    emit hudToolStatus(card.status == AgentView::ToolCardStatus::Running
                           ? card.title + QStringLiteral("…")
                           : QString());
}

void AgentController::showPageApproval(const QJsonObject &request) {
    if (m_page != nullptr) m_page->showApproval(request);
    if (isHudSession()) emit hudApproval(request);
}

void AgentController::hidePageApproval() {
    if (m_page != nullptr) m_page->hideApproval();
    if (isHudSession()) emit hudApprovalHidden();
}

void AgentController::setPageStreaming(bool streaming) {
    if (m_page != nullptr) m_page->setStreaming(streaming);
    if (isHudSession()) emit hudStreaming(streaming);
}

void AgentController::removeTrailingFailedAssistant() {
    while (!m_session.messages.isEmpty() &&
           m_session.messages.constLast().role == Agent::Role::Assistant &&
           m_session.messages.constLast().status != Agent::MessageStatus::Complete) {
        const QString id = m_session.messages.constLast().id;
        m_session.messages.removeLast();
        if (m_page != nullptr) m_page->removeMessage(id);
    }
}

QString AgentController::configurationProblem() const {
    QString problem;
    if (!AgentProviderAdapters::validateProfile(m_profile, &problem)) {
        return problem;
    }
    if (currentApiKey().isEmpty() && m_profile.authMode != QLatin1String("none")) {
        return QCoreApplication::translate("AgentController", "无可用的 API Key，请先在设置中配置。");
    }
    return {};
}

bool AgentController::ensureBlankSession() {
    if (m_loop->busy()) {
        m_loop->cancel();
        flushSave(true);
    }
    // 空会话复用：当前这条还没内容就继续用它；否则盘上已有现成的空「新对话」就切过去，
    // 不再多建一条同名空会话。
    if (m_session.meta.id.isEmpty() || !m_session.messages.isEmpty() || m_session.meta.instanceLock.isValid()) {
        QString reuseId;
        QList<AgentSessionMeta> metas;
        m_store.list(&metas, nullptr);
        for (const AgentSessionMeta &meta : metas) {
            if (meta.messageCount == 0 && !meta.corrupt && !meta.archived && !meta.encrypted &&
                meta.deletionState == QLatin1String("none") && !meta.instanceLock.isValid() &&
                AgentSessionTitle::isDefault(meta.title)) {
                reuseId = meta.id;
                break;
            }
        }
        if (!reuseId.isEmpty()) {
            selectSession(reuseId);
            if (m_session.meta.id == reuseId) return true;
        }
        AgentSession created;
        QString problem;
        if (!m_store.create(&created, &problem)) {
            if (m_page != nullptr) m_page->showNotice(problem);
            return false;
        }
        m_session = created;
        m_taskLedger->onWorkflowReset();
    }
    return true;
}

void AgentController::onNewSession() {
    if (!ensureBlankSession()) return;
    refreshSessions();
    updateHeader();
    refreshApiState();
}

bool AgentController::askAboutCrash(const QString &context, const QString &instanceId) {
    if (m_page == nullptr || m_page->composer() == nullptr) return false;
    // 没配模型时先把设置页摆出来，别先切走用户的会话再报错。
    const QString problem = configurationProblem();
    if (!problem.isEmpty()) {
        m_page->showNotice(problem);
        openSettings();
        return false;
    }
    // 崩溃转发一律另起一条会话：旧对话里的证据、计划和实例锁都属于另一次事故。
    if (!ensureBlankSession()) return false;
    const AgentSkill crash = AgentSkillRegistry::find(QStringLiteral("crash-rescue"));
    if (crash.id.isEmpty() || !crash.promptAvailable()) {
        logPromptProblem(crash);
        m_page->showNotice(QCoreApplication::translate(
            "AgentController", "崩溃急救模式的提示词不可用，请重启启动器后再试。"));
        return false;
    }
    if (m_workflow.skill().id != crash.id) {
        disableAutoSafe(QStringLiteral("切换模式"));  // i18n-ignore
        m_workflow.setSkill(crash);
    }
    m_session.meta.skill = crash.id;
    // 这次崩的是哪个实例，就锁哪个：用户点的是这张卡片，算他认了这个实例。
    lockCrashInstance(instanceId);
    flushSave(true);
    refreshSessions();
    refreshSkillUi();
    updateHeader();

    const QString prompt =
        tr("「%1」刚刚异常退出。按崩溃急救流程直接开工：先取崩溃快照和日志证据，再提交修复计划，"
           "批准后在工作区里改、隔离启动验证、提交或回滚；能自己做的不要只给我人工步骤。"
           "全部做完再汇报结论、回退方式和未解决项。\n\n%2")
            .arg(crashInstanceLabel(instanceId), context.left(6000));
    // Auto-safe 那一问必须排在 onSend **之前**：onSend 一发出，Loop 立刻开始流式请求，
    // 覆盖层随即被审批卡占住，这时候再 ask() 会直接返回 -1（用户看到的就是"弹了但开了没反应"）。
    offerAutoSafeForCrash();
    m_page->composer()->setPlainText(prompt);
    m_page->composer()->setFocus(Qt::OtherFocusReason);
    onSend(prompt);
    return true;
}

QString AgentController::crashInstanceLabel(const QString &instanceId) const {
    for (const AgentInstanceInfo &info : instances()) {
        if (info.id == instanceId && !info.name.isEmpty()) return info.name;
    }
    return instanceId.isEmpty() ? m_session.meta.instanceLock.name
                                : QCoreApplication::translate("AgentController", "锁定的实例");
}

void AgentController::lockCrashInstance(const QString &instanceId) {
    if (instanceId.isEmpty() || m_session.meta.id.isEmpty()) return;
    if (m_session.meta.instanceLock.id == instanceId) return;
    AgentInstanceInfo target;
    for (const AgentInstanceInfo &info : instances()) {
        if (info.id == instanceId) target = info;
    }
    if (!target.isValid() || !target.exists) {
        // 不在当前游戏目录（换个目录打开的启动器、或者实例已经删了）：不锁，留给第一次
        // 实例工具调用按主页当前实例锁定，与原来那条路径一致。
        return;
    }
    QString problem;
    if (!AgentInstanceLocks::switchTo(&m_session, target, &problem)) {
        m_page->showNotice(problem);
        return;
    }
    QString saveProblem;
    if (!m_store.save(m_session, true, &saveProblem)) {
        m_session.meta.instanceLock = {};
        m_page->showNotice(QCoreApplication::translate("AgentController",
                                                       "保存实例锁定设置失败：%1")
                               .arg(saveProblem));
    }
}

void AgentController::offerAutoSafeForCrash() {
    if (m_page == nullptr || m_overlay == nullptr) return;
    // 验证工程会主动制造崩溃并点这条入口；那里只量会话/模式/实例，不等人点卡片。
    if (qEnvironmentVariableIntValue("WTFML_SUPPRESS_AGENT_PROMPT") == 1
        || (QCoreApplication::instance() != nullptr
            && QCoreApplication::instance()->property("wtfml.suppressAgentPrompt").toBool())) {
        return;
    }
    const QString skill = m_workflow.skill().id;
    if (skill != QStringLiteral("crash-rescue") && skill != QStringLiteral("mods")) return;
    if (m_autoSafe.enabled()) return;
    const int choice = InlineMessage::ask(
        m_overlay, MessageKind::Question,
        QCoreApplication::translate("AgentController", "要不要打开 Auto-safe"),
        QCoreApplication::translate(
            "AgentController",
            "打开后，计划一旦批准就按计划执行到事务结束：计划内的写盘和测试启动不再逐步弹审批。\n\n"
            "开着就一直有效；验证失败自动回滚；事务结束写审计。"
            "java.path、args.extraJvm、saves/ 和跨工作区写入无论如何都会被拒绝。\n\n"
            "不打开也可以修，只是每一步写盘都要你点一次「允许」。"),
        QStringList{QCoreApplication::translate("AgentController", "打开 Auto-safe"),
                    QCoreApplication::translate("AgentController", "逐步确认")},
        1 /* 默认落在「逐步确认」：这是 D12 的默认关 */, -1);
    if (choice != 0) return;
    if (!enableAutoSafeForCurrentSession()) {
        // 开着没反应是最糟的反馈：失败原因已经在 showNotice 里写过，这里再进日志留一条。
        AgentSessionLog::append(m_session.meta.id, QStringLiteral("autosafe"),
                                QStringLiteral("enable failed (from crash prompt)"));
    }
}

QString AgentController::carryOverSummary() const {
    if (m_session.messages.isEmpty()) return {};
    QStringList parts;
    const QString title = m_session.meta.title.trimmed();
    if (!title.isEmpty()) {
        parts.append(QCoreApplication::translate("AgentController", "上一段对话：%1").arg(title));
    }
    // 最后三条你说的话（截短）：比整段历史短得多，又能说明当时在做什么。
    QStringList userLines;
    for (int i = m_session.messages.size() - 1; i >= 0 && userLines.size() < 3; --i) {
        const Agent::Message &message = m_session.messages.at(i);
        if (message.role != Agent::Role::User) continue;
        const QString text = message.content.simplified();
        if (text.isEmpty()) continue;
        userLines.prepend(text.left(120));
    }
    if (!userLines.isEmpty()) {
        parts.append(QCoreApplication::translate("AgentController", "当时问过：")
                     + userLines.join(QStringLiteral(" / ")));
    }
    // 用过的工具名去重：说明"已经查过什么"，新会话不用从头再来。
    QStringList tools;
    for (const Agent::Message &message : m_session.messages) {
        if (message.role != Agent::Role::Tool || message.toolName.isEmpty()) continue;
        const QString name = AgentToolRegistry::internalName(message.toolName);
        if (!tools.contains(name)) tools.append(name);
        if (tools.size() >= 12) break;
    }
    if (!tools.isEmpty()) {
        parts.append(QCoreApplication::translate("AgentController", "已经用过：")
                     + tools.join(QStringLiteral(", ")));
    }
    if (parts.isEmpty()) return {};
    return QCoreApplication::translate("AgentController",
                                       "下面接着这一段继续（上下文太长，已经另起一段对话）：\n%1")
        .arg(parts.join(QLatin1Char('\n')));
}

bool AgentController::startHudSession() {
    // 空会话复用与新建都走「新对话」那条路（`ensureBlankSession()`）；在飞的那一段先停。
    if (!ensureBlankSession()) return false;
    m_hudSessionId = m_session.meta.id;
    updateHeader();
    refreshSessions();
    return true;
}

void AgentController::sendFromHud(const QString &text) {
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty() || m_loop->busy()) return;
    // 会话生命周期（§4.1）：HUD 这一段还活着就接着用，走到终态之后 B7 会 `endHudSession()`，
    // 下一次提交因此另起一条。
    if (!isHudSession() && !startHudSession()) return;
    // HUD 的每一句话都走「启动游戏」：不进模式胶囊（P4），也不锁实例（§5.2）。
    const AgentSkill play = AgentSkillRegistry::find(QStringLiteral("play"));
    if (play.id.isEmpty() || !play.promptAvailable()) {
        logPromptProblem(play);
        if (m_page != nullptr) {
            m_page->showNotice(QCoreApplication::translate(
                "AgentController", "「启动游戏」模式的提示词不可用，请重启启动器后再试。"));
        }
        return;
    }
    if (m_workflow.skill().id != play.id) {
        disableAutoSafe(QStringLiteral("切换模式"));  // i18n-ignore
        m_workflow.setSkill(play);
        if (m_execution != nullptr) m_execution->beginIncident();
        m_taskLedger->onWorkflowReset();
    }
    m_session.meta.skill = play.id;
    applySkillToLoop();
    refreshSkillUi();
    onSend(trimmed);
}

void AgentController::onSend(const QString &text) {
    if (m_loop->busy()) return;
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return;

    refreshApiState();
    const QString problem = configurationProblem();
    if (!problem.isEmpty()) {
        if (m_page != nullptr) m_page->showNotice(problem);
        openSettings();
        return;
    }
    if (!m_workflow.skill().promptAvailable()) {
        logPromptProblem(m_workflow.skill());
        if (m_page != nullptr) {
            m_page->showNotice(QCoreApplication::translate(
                "AgentController", "当前模式的提示词不可用，请重启启动器后再试。"));
        }
        return;
    }
    if (m_session.meta.id.isEmpty()) {
        AgentSession created;
        QString createProblem;
        if (!m_store.create(&created, &createProblem)) {
            if (m_page != nullptr) m_page->showNotice(createProblem);
            return;
        }
        m_session = created;
    }

    // 不再按「上一轮用到 90% 就另起一段」切会话：超预算由摘要压缩就地处理，
    // 用户挑什么时候开新会话由提示条引导（见 `refreshCompactionHint`）。
    QString textForSend = trimmed;
    if (!m_pendingCarryOver.isEmpty()) {
        textForSend = m_pendingCarryOver + QStringLiteral("\n\n") + trimmed;
        m_pendingCarryOver.clear();
    }
    // 上一次处置还没收尾（重启过、或者用户隔了一会儿又说"继续"）：把已知状态带给模型，
    // 它就不必靠聊天记忆猜下一步，也不会把同一份证据重采一遍。
    if (resumeHasProgress()) {
        const QString briefing = resumeBriefing();
        if (!briefing.isEmpty()) {
            textForSend = briefing + QStringLiteral("\n\n") + textForSend;
        }
    }
    removeTrailingFailedAssistant();
    const AgentRedaction::Result redacted = AgentRedaction::redact(textForSend);
    if (redacted.containsCredentials()) {
        if (m_page != nullptr) {
            m_page->showNotice(QCoreApplication::translate("AgentController", "检测到疑似凭据（%1），已在本机遮挡后再发送。")
                                   .arg(redacted.kinds.join(QCoreApplication::translate("AgentController", "、"))));
        }
    }
    const QString content = redacted.text;
    if (content.trimmed().isEmpty()) {
        if (m_page != nullptr) m_page->showNotice(QCoreApplication::translate("AgentController", "消息只包含凭据，已取消发送。"));
        return;
    }

    Agent::Message user;
    user.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    user.role = Agent::Role::User;
    user.content = content;
    user.modelContext = AgentContextBuilder::runtimeContextLine();
    if (m_workflow.active()) {
        user.modelContext += QStringLiteral("\nWorkflow state at the start of this turn (launcher metadata): %1")
                                .arg(QString::fromUtf8(QJsonDocument(m_workflow.statusJson())
                                                           .toJson(QJsonDocument::Compact)));
    }
    user.status = Agent::MessageStatus::Complete;
    user.createdAt = QDateTime::currentDateTimeUtc();
    m_session.messages.append(user);
    if (m_session.meta.title.isEmpty() || m_session.meta.title == QCoreApplication::translate("AgentController", "新对话")) {
        m_session.meta.title = AgentSessionTitle::fromMessage(content);
    }
    m_session.meta.provider = QJsonObject{{QStringLiteral("profileId"), m_profile.id},
                                          {QStringLiteral("model"), m_profile.model},
                                          {QStringLiteral("deployment"), m_profile.deployment}};
    if (m_page != nullptr) {
        upsertPageMessage(viewMessage(user));
        m_page->setTitle(m_session.meta.title);
        m_page->composer()->clear();
        m_page->showNotice(QString());
    }
    AgentSessionLog::append(
        m_session.meta.id, QStringLiteral("send"),
        QStringLiteral("user chars=%1 skill=%2 autosafe=%3 text=%4")
            .arg(content.size())
            .arg(m_workflow.skill().id,
                 m_autoSafe.enabled() ? QStringLiteral("on") : QStringLiteral("off"),
                 content.simplified().left(120)));
    flushSave(true);
    refreshSessions();

    applySkillToLoop();
    m_loop->setSessionToolCalls(m_session.meta.toolCalls);
    m_loop->setHistory(m_session.messages);
    m_loop->start();
}

void AgentController::refreshCompactionHint() {
    if (m_page == nullptr) return;
    m_page->setEmptyConversationHint(QCoreApplication::translate(
        "AgentController", "不同的问题请分别新建会话。"));
    const bool compacted = !m_session.summary.isEmpty();
    const bool longContext = m_lastContextPercent >= kLongContextPercent;
    // HUD 不显示提示条：那一小块地方只放对话本身。
    m_page->setConversationHint((compacted || longContext) && !isHudSession(),
                                QCoreApplication::translate(
                                    "AgentController",
                                    "对话已较长，可能影响模型的判断。建议新建会话；不同的问题请分别新建会话。"));
}

void AgentController::onStop() {
    if (!m_loop->busy()) return;
    m_loop->cancel();
    m_saveTimer->stop();
    flushSave(true);
    setPageStreaming(false);
    const QString notice = QCoreApplication::translate("AgentController", "已停止生成，已保留收到的部分。");
    if (m_page != nullptr) m_page->showNotice(notice);
    if (isHudSession()) emit hudNotice(notice);
    refreshSessions();
}

bool AgentController::showHudSession() {
    if (m_hudSessionId.isEmpty()) return false;
    if (m_session.meta.id != m_hudSessionId) {
        selectSession(m_hudSessionId);
        refreshSessions();
    }
    return true;
}

void AgentController::onRetry(const QString &messageId) {
    if (m_loop->busy()) return;
    if (m_session.messages.isEmpty()) return;
    qsizetype assistantIndex = m_session.messages.size() - 1;
    while (assistantIndex >= 0) {
        const auto &message = m_session.messages.at(assistantIndex);
        if (message.role != Agent::Role::Tool) break;
        const auto result = QJsonDocument::fromJson(message.content.toUtf8()).object();
        if (message.errorKind != Agent::ErrorKind::Cancelled ||
            !result.value(QStringLiteral("data")).toObject().value(QStringLiteral("notExecuted")).toBool()) return;
        --assistantIndex;
    }
    if (assistantIndex < 0) return;
    const Agent::Message last = m_session.messages.at(assistantIndex);
    if (last.id != messageId || last.role != Agent::Role::Assistant ||
        (last.status != Agent::MessageStatus::Interrupted && last.status != Agent::MessageStatus::Error)) return;
    m_session.messages.resize(assistantIndex + 1);
    removeTrailingFailedAssistant();
    flushSave(false);
    applySkillToLoop();
    m_loop->setSessionToolCalls(m_session.meta.toolCalls);
    m_loop->setHistory(m_session.messages);
    m_loop->start();
}

void AgentController::onRename(const QString &sessionId, const QString &title) {
    QString problem;
    if (!m_store.rename(sessionId, title, &problem)) {
        if (m_page != nullptr) m_page->showNotice(problem);
        return;
    }
    if (m_session.meta.id == sessionId) {
        m_session.meta.title = title.simplified().isEmpty() ? QCoreApplication::translate("AgentController", "新对话")
                                                            : title.simplified().left(80);
        if (m_page != nullptr) m_page->setTitle(m_session.meta.title);
    }
    refreshSessions();
}

void AgentController::onPin(const QString &sessionId, bool pinned) {
    QString problem;
    if (!m_store.setPinned(sessionId, pinned, &problem)) {
        if (m_page != nullptr) m_page->showNotice(problem);
        return;
    }
    if (m_session.meta.id == sessionId) m_session.meta.pinned = pinned;
    refreshSessions();
}

void AgentController::onDelete(const QString &sessionId) {
    if (sessionId.isEmpty()) return;
    const int choice = InlineMessage::ask(
        m_overlay, MessageKind::Question, QCoreApplication::translate("AgentController", "删除会话"),
        QCoreApplication::translate("AgentController", "只会删除会话正文、恢复快照和本会话 artifacts；"
                                                       "文件维护备份会保留。确认删除？"),
        QStringList{QCoreApplication::translate("AgentController", "删除"), QCoreApplication::translate("AgentController", "取消")}, 1, 0);
    if (choice != 0) return;

    if (m_session.meta.id == sessionId && m_loop->busy()) {
        m_loop->cancel();
        if (m_compositeEngine != nullptr && m_compositeEngine->committing()) {
            if (m_page != nullptr) {
                m_page->showNotice(QCoreApplication::translate("AgentController", "文件正在提交，无法安全停止，暂不删除会话。"));
            }
            return;
        }
    }
    QString problem;
    if (!m_store.requestDeletion(sessionId, &problem) ||
        !m_store.completeDeletion(sessionId, &problem, nullptr)) {
        if (m_page != nullptr) m_page->showNotice(problem);
        return;
    }
    if (m_session.meta.id == sessionId) {
        m_session = {};
        m_savePending = false;
        m_saveTimer->stop();
    }
    QList<AgentSessionMeta> metas;
    m_store.list(&metas, nullptr);
    if (metas.isEmpty()) {
        if (m_page != nullptr) {
            m_page->setSessions({});
            m_page->setCurrentSession(QString());
            m_page->clearMessages();
            m_page->setTitle(QCoreApplication::translate("AgentController", "新对话"));
        }
    } else {
        selectSession(metas.constFirst().id);
    }
    refreshSessions();
}

void AgentController::onEncryptToggled(bool encrypted) {
    if (m_session.meta.id.isEmpty() || m_session.meta.encrypted == encrypted) return;
    AgentSession updated = m_session;
    updated.meta.encrypted = encrypted;
    QString problem;
    if (!m_store.save(updated, false, &problem)) {
        if (m_page != nullptr) {
            m_page->showNotice(problem);
            m_page->setEncryptionChecked(m_session.meta.encrypted);
        }
        return;
    }
    m_session.meta.encrypted = encrypted;
    if (m_page != nullptr) {
        m_page->setEncryptionChecked(encrypted);
        m_page->showNotice(encrypted ? QCoreApplication::translate("AgentController", "本会话已加密存储（绑定当前 Windows 用户）")
                                     : QCoreApplication::translate("AgentController", "此会话改为明文存储"));
    }
    refreshSessions();
}

bool AgentController::deleteSessionForTest(const QString &sessionId) {
    if (sessionId.isEmpty()) return false;
    if (m_loop->busy()) m_loop->cancel();
    if (m_compositeEngine != nullptr && m_compositeEngine->committing()) return false;
    QString problem;
    if (!m_store.requestDeletion(sessionId, &problem) ||
        !m_store.completeDeletion(sessionId, &problem, nullptr)) {
        return false;
    }
    if (m_session.meta.id == sessionId) {
        m_session = {};
        m_savePending = false;
        m_saveTimer->stop();
    }
    QList<AgentSessionMeta> metas;
    m_store.list(&metas, nullptr);
    if (metas.isEmpty()) {
        if (m_page != nullptr) {
            m_page->setSessions({});
            m_page->setCurrentSession(QString());
            m_page->clearMessages();
        }
    } else {
        selectSession(metas.constFirst().id);
    }
    refreshSessions();
    return true;
}

void AgentController::setInstanceContextProvider(InstanceProvider provider) {
    m_instanceProvider = std::move(provider);
    m_useTestInstance = false;
    updateInstanceChip();
}

void AgentController::setInstanceListProvider(InstanceListProvider provider) {
    m_instanceListProvider = std::move(provider);
}

void AgentController::setInstanceContextForTest(const QString &rootPath,
                                                const AgentInstanceInfo &info) {
    m_testRootPath = rootPath;
    m_testInstance = info;
    m_useTestInstance = true;
    updateInstanceChip();
}

void AgentController::approveToolForTest(bool approved) { onApproval(approved); }

AgentToolContext AgentController::toolContext(QString *problem) {
    AgentToolContext context;
    context.sessionId = m_session.meta.id;
    context.sessionTitle = m_session.meta.title;
    context.providerHost = QUrl(m_profile.baseUrl).host();
    context.strictEgress = AgentSettings::strictEgress();
    if (context.sessionId.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentController", "新建会话后再使用文件工具。");
        }
        return context;
    }
    const AgentInstanceInfo current = homeInstance();
    if (!m_session.meta.instanceLock.isValid()) {
        if (!current.isValid() || !current.exists) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentController", "NeedsInstanceLock："
                                                                          "请先在主页选择实例；不会自动选择。");
            }
            return context;
        }
        QString lockProblem;
        if (!AgentInstanceLocks::lock(&m_session, current, &lockProblem)) {
            if (problem != nullptr) *problem = lockProblem;
            return context;
        }
        QString saveProblem;
        if (!m_store.save(m_session, true, &saveProblem)) {
            m_session.meta.instanceLock = {};
            if (problem != nullptr) *problem = QCoreApplication::translate("AgentController", "保存实例锁定设置失败：%1").arg(saveProblem);
            return context;
        }
        if (m_page != nullptr) {
            m_page->showNotice(QCoreApplication::translate("AgentController", "本会话已锁定实例：%1").arg(current.name));
        }
        refreshSessions();
        updateInstanceChip();
    }
    if (!AgentInstanceLocks::isUsable(m_session.meta.instanceLock, lockedInstance())) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentController", "InstanceUnavailable：锁定实例不在当前游戏目录或已被删除。");
        }
        return context;
    }
    context.instanceId = m_session.meta.instanceLock.id;
    context.instanceName = m_session.meta.instanceLock.name;
    m_workflow.setInstanceId(context.instanceId);
    context.gameRootId = m_session.meta.instanceLock.gameRootId;
    context.rootPath = m_useTestInstance ? m_testRootPath : AppPaths::versionDir(context.instanceId);
    if (!QFileInfo::exists(context.rootPath)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentController", "InstanceUnavailable：锁定实例目录不存在。");
    }
    return context;
}

AgentInstanceInfo AgentController::homeInstance() const {
    if (m_useTestInstance) return m_testInstance;
    return m_instanceProvider ? m_instanceProvider() : AgentInstanceInfo{};
}

QList<AgentInstanceInfo> AgentController::instances() const {
    if (!m_useTestInstance && m_instanceListProvider) return m_instanceListProvider();
    // 没接实例清单（测试 / 早期构造）时，可选的只有主页当前那一个。
    const AgentInstanceInfo home = homeInstance();
    return home.isValid() ? QList<AgentInstanceInfo>{home} : QList<AgentInstanceInfo>{};
}

AgentInstanceInfo AgentController::lockedInstance() const {
    const AgentInstanceLock &lock = m_session.meta.instanceLock;
    for (const AgentInstanceInfo &info : instances())
        if (info.id == lock.id) return info;
    return {};
}

void AgentController::updateInstanceChip() {
    // 会话或实例刚变过：把这两个值同步给 Auto-safe 的复核（换一个就失效）。
    syncAutoSafeContext();
    if (m_page == nullptr) return;
    const AgentInstanceLock &lock = m_session.meta.instanceLock;
    m_page->setInstanceChip(AgentInstanceLocks::chipText(lock, lock.isValid() ? lockedInstance() : homeInstance()),
                            lock.isValid());
}

void AgentController::onInstanceMenuRequested() {
    if (m_page == nullptr) return;
    QList<AgentView::InstanceOption> options;
    for (const AgentInstanceInfo &info : instances())
        if (info.isValid() && info.exists) options.append({info.id, info.name.isEmpty() ? info.id : info.name});
    m_page->showInstanceMenu(options, m_session.meta.instanceLock.id);
}

void AgentController::onInstanceChosen(const QString &instanceId) {
    if (m_page == nullptr) return;
    if (m_loop->busy() || !m_session.pendingApproval.isEmpty()) {
        m_page->showNotice(QCoreApplication::translate("AgentController", "有待确认或执行中的操作，暂不能切换实例。"));
        return;
    }
    const AgentInstanceLock old = m_session.meta.instanceLock;
    if (instanceId == old.id) return;
    AgentInstanceInfo target;
    if (!instanceId.isEmpty()) {
        for (const AgentInstanceInfo &info : instances())
            if (info.id == instanceId) target = info;
        if (!target.isValid() || !target.exists) {
            m_page->showNotice(QCoreApplication::translate("AgentController", "实例「%1」已不在当前游戏目录。").arg(instanceId));
            return;
        }
    }
    // 已关联过实例、对话里也有了内容：旧实例上的证据和计划不再适用，建议另开会话（D8：切换须显式确认）。
    if (old.isValid() && !m_session.messages.isEmpty() && m_overlay != nullptr) {
        const int choice = InlineMessage::ask(
            m_overlay, MessageKind::Question, QCoreApplication::translate("AgentController", "切换实例"),
            QCoreApplication::translate("AgentController", "本会话的记录属于「%1」，切换后旧计划作废，建议新建会话。").arg(old.name),
            QStringList{QCoreApplication::translate("AgentController", "新建会话"), QCoreApplication::translate("AgentController", "在本会话切换"), QCoreApplication::translate("AgentController", "取消")}, 2, 0);
        if (choice == 0) onNewSession();
        else if (choice != 1) return;
    }
    if (m_session.meta.id.isEmpty()) {
        AgentSession created;
        QString createProblem;
        if (!m_store.create(&created, &createProblem)) {
            m_page->showNotice(createProblem);
            return;
        }
        m_session = created;
    }
    QString problem;
    if (target.isValid()) {
        if (!AgentInstanceLocks::switchTo(&m_session, target, &problem)) {
            m_page->showNotice(problem);
            return;
        }
    } else {
        m_session.meta.instanceLock = {};  // 跟随主页：下一次实例操作时再锁定主页当前实例
    }
    m_session.pendingApproval = {};
    flushSave(true);
    refreshSessions();
    updateHeader();
    m_page->showNotice(target.isValid() ? QCoreApplication::translate("AgentController", "本会话已关联实例：%1").arg(target.name)
                                        : QCoreApplication::translate("AgentController", "本会话改为跟随主页实例"));
}

void AgentController::onExport(const QString &sessionId) {
    if (m_page == nullptr || sessionId.isEmpty()) return;
    AgentSession session = m_session;
    QString problem;
    if (session.meta.id != sessionId && !m_store.load(sessionId, &session, &problem)) {
        InlineMessage::warning(m_overlay, QCoreApplication::translate("AgentController", "导出失败"), problem);
        return;
    }
    QString name = session.meta.title.isEmpty() ? QCoreApplication::translate("AgentController", "新对话") : session.meta.title;
    name.replace(QRegularExpression(QStringLiteral(R"([\\/:*?"<>|])")), QStringLiteral("_"));
    const QString path = QFileDialog::getSaveFileName(
        m_page->window(), QCoreApplication::translate("AgentController", "导出会话"),
        QDir(QStandardPaths::writableLocation(QStandardPaths::DesktopLocation)).filePath(name + QStringLiteral(".md")),
        QCoreApplication::translate("AgentController", "Markdown (*.md);;所有文件 (*)"));
    if (path.isEmpty()) return;
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) ||
        file.write(AgentSessionExport::toMarkdown(session).toUtf8()) < 0 || !file.commit()) {
        InlineMessage::warning(m_overlay, QCoreApplication::translate("AgentController", "导出失败"),
                               QCoreApplication::translate("AgentController", "无法写入 %1：%2。"
                                                                              "请更换位置后重试。")
                                   .arg(QDir::toNativeSeparators(path), file.errorString()));
        return;
    }
    m_page->showNotice(QCoreApplication::translate("AgentController", "会话已导出：%1").arg(QDir::toNativeSeparators(path)));
}

void AgentController::stopMcpServers() {
    if (m_mcpManager != nullptr) m_mcpManager->stopAll();
}

AgentView::McpServerDraft AgentController::draftFrom(const McpServerConfig &server) const {
    AgentView::McpServerDraft draft;
    draft.id = server.id;
    draft.name = server.name;
    draft.command = server.command;
    draft.arguments = server.arguments.join(QChar('\n'));
    draft.workingDirectory = server.workingDirectory;
    draft.environmentNames = server.environmentNames.join(QStringLiteral(", "));
    draft.enabled = server.enabled;
    return draft;
}

McpServerConfig AgentController::serverFrom(const AgentView::McpServerDraft &draft) const {
    McpServerConfig server;
    server.id = draft.id.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : draft.id;
    server.name = draft.name;
    server.command = draft.command;
    for (const QString &line : draft.arguments.split(QChar('\n'), Qt::SkipEmptyParts)) {
        const QString argument = line.trimmed();
        if (!argument.isEmpty()) server.arguments.append(argument);
    }
    server.workingDirectory = draft.workingDirectory;
    const QStringList names =
        draft.environmentNames.split(QRegularExpression(QStringLiteral("[,;\\s]+")),
                                     Qt::SkipEmptyParts);
    for (const QString &name : names) {
        if (!name.trimmed().isEmpty()) server.environmentNames.append(name.trimmed());
    }
    server.enabled = draft.enabled;
    return server;
}

void AgentController::refreshMcpPage() {
    if (m_mcpPage == nullptr || m_mcpManager == nullptr) return;
    QList<AgentView::McpServerRow> rows;
    for (const McpServerConfig &server : m_mcpManager->servers()) {
        AgentView::McpServerRow row;
        row.id = server.id;
        row.name = server.name;
        row.command = server.command;
        row.enabled = server.enabled;
        row.state = McpClient::stateName(m_mcpManager->state(server.id));
        row.detail = m_mcpManager->stateDetail(server.id);
        McpConfirmation confirmation;
        if (m_mcpStore.confirmation(server.id, &confirmation) &&
            confirmation.configHash == server.configHash()) {
            row.identityShort = confirmation.identity.sha256.left(12);
        }
        for (const McpToolDescriptor &tool : m_mcpManager->tools()) {
            if (tool.serverId == server.id) ++row.toolCount;
        }
        rows.append(row);
    }
    m_mcpPage->setServers(rows);
}

bool AgentController::confirmAndStart(const QString &serverId, bool reconnect) {
    if (m_mcpManager == nullptr) return false;
    McpTrustStore::GateResult gate;
    QString problem;
    const McpManager::StartResult result =
        reconnect ? m_mcpManager->reconnect(serverId, &gate, &problem)
                  : m_mcpManager->start(serverId, &gate, &problem);
    if (result == McpManager::StartResult::Blocked) {
        if (m_page != nullptr) m_page->showNotice(problem);
        if (m_mcpPage != nullptr) m_mcpPage->setLog(problem);
        refreshMcpPage();
        return false;
    }
    if (result == McpManager::StartResult::Started) {
        refreshMcpPage();
        return true;
    }
    QString text = QCoreApplication::translate("AgentController", "服务器：%1\n%2\n\n参数：%3\n工作目录：%4\n环境变量：%5\n\n该服务器以当前 Windows 用户权限运行，可能读写本机文件与网络；仅添加可信服务器。")
                       .arg(gate.server.name, gate.identity.summary(),
                            gate.server.arguments.isEmpty()
                                ? QCoreApplication::translate("AgentController", "（无）")
                                : gate.server.arguments.join(QStringLiteral("  ")),
                            gate.server.workingDirectory.isEmpty()
                                ? QCoreApplication::translate("AgentController", "（智能体数据目录）")
                                : gate.server.workingDirectory,
                            gate.server.environmentNames.isEmpty()
                                ? QCoreApplication::translate("AgentController", "（不继承）")
                                : gate.server.environmentNames.join(QCoreApplication::translate("AgentController", "、")));
    if (!gate.reason.isEmpty()) text = gate.reason + QStringLiteral("\n\n") + text;
    const int choice = InlineMessage::ask(
        m_overlay, MessageKind::Question,
        reconnect ? QCoreApplication::translate("AgentController", "重新连接 MCP 服务器") : QCoreApplication::translate("AgentController", "启动 MCP 服务器"),
        text, QStringList{QCoreApplication::translate("AgentController", "确认并连接"), QCoreApplication::translate("AgentController", "取消")}, 1, 1);
    if (choice != 0) {
        if (m_mcpPage != nullptr) m_mcpPage->setLog(QCoreApplication::translate("AgentController", "已取消：未启动服务器。"));
        refreshMcpPage();
        return false;
    }
    McpTrustStore::GateResult confirmed;
    if (!m_mcpStore.confirm(serverId,
                            reconnect ? QStringLiteral("reconnect") : QStringLiteral("start"),
                            &confirmed, &problem)) {
        if (m_page != nullptr) m_page->showNotice(problem);
        refreshMcpPage();
        return false;
    }
    const McpManager::StartResult started = m_mcpManager->startConfirmed(serverId, &problem);
    if (started != McpManager::StartResult::Started) {
        if (m_page != nullptr) m_page->showNotice(problem);
        if (m_mcpPage != nullptr) m_mcpPage->setLog(problem);
    }
    refreshMcpPage();
    return started == McpManager::StartResult::Started;
}

void AgentController::onMcpConnect(const QString &serverId) {
    const bool wasConnected = m_mcpManager != nullptr &&
                              m_mcpManager->state(serverId) != McpClient::State::Idle;
    confirmAndStart(serverId, wasConnected);
}

void AgentController::onMcpDisconnect(const QString &serverId) {
    if (m_mcpManager == nullptr) return;
    m_mcpManager->stop(serverId);
    if (m_mcpPage != nullptr) m_mcpPage->setLog(QCoreApplication::translate("AgentController", "已断开。重新连接前须再次确认。"));
    refreshMcpPage();
}

void AgentController::onMcpAdd() {
    if (m_mcpManager == nullptr || m_mcpPage == nullptr) return;
    AgentView::McpServerDraft draft;
    draft.enabled = true;
    if (!AgentMcpPage::editDraft(m_mcpPage, QCoreApplication::translate("AgentController", "添加 MCP 服务器"), &draft)) return;
    const McpServerConfig server = serverFrom(draft);
    const QString problem = McpTrustStore::validateConfig(server);
    if (!problem.isEmpty()) {
        m_mcpPage->setLog(problem);
        return;
    }
    QString saveProblem;
    if (!m_mcpStore.upsert(server, &saveProblem)) {
        m_mcpPage->setLog(saveProblem);
        return;
    }
    m_mcpManager->reload(&saveProblem);
    m_mcpPage->setLog(QCoreApplication::translate("AgentController", "已保存「%1」，首次启动前须确认可执行文件身份。")
                          .arg(server.name));
    refreshMcpPage();
}

void AgentController::onMcpEdit(const QString &serverId) {
    if (m_mcpManager == nullptr || m_mcpPage == nullptr) return;
    McpServerConfig existing;
    for (const McpServerConfig &server : m_mcpManager->servers()) {
        if (server.id == serverId) existing = server;
    }
    if (!existing.isValid()) return;
    AgentView::McpServerDraft draft = draftFrom(existing);
    if (!AgentMcpPage::editDraft(m_mcpPage, QCoreApplication::translate("AgentController", "编辑 MCP 服务器"), &draft)) return;
    const McpServerConfig updated = serverFrom(draft);
    const QString problem = McpTrustStore::validateConfig(updated);
    if (!problem.isEmpty()) {
        m_mcpPage->setLog(problem);
        return;
    }
    if (m_mcpManager->state(serverId) != McpClient::State::Idle) {
        // 改配置就断开：重启必须重新确认，不能拿旧确认继续跑。
        m_mcpManager->stop(serverId);
    }
    QString saveProblem;
    if (!m_mcpStore.upsert(updated, &saveProblem)) {
        m_mcpPage->setLog(saveProblem);
        return;
    }
    m_mcpManager->reload(&saveProblem);
    m_mcpPage->setLog(QCoreApplication::translate("AgentController", "已保存「%1」；配置已变更，下次启动须重新确认。")
                          .arg(updated.name));
    refreshMcpPage();
}

void AgentController::onMcpRemove(const QString &serverId) {
    if (m_mcpManager == nullptr || m_mcpPage == nullptr) return;
    const int choice = InlineMessage::ask(
        m_overlay, MessageKind::Question, QCoreApplication::translate("AgentController", "删除 MCP 服务器"),
        QCoreApplication::translate("AgentController", "删除此服务器的配置和确认记录；仅删除配置，不删除本机程序。"),
        QStringList{QCoreApplication::translate("AgentController", "删除"),
                    QCoreApplication::translate("AgentController", "取消")},
        1, 1);
    if (choice != 0) return;
    m_mcpManager->stop(serverId);
    QString problem;
    if (!m_mcpStore.remove(serverId, &problem)) {
        m_mcpPage->setLog(problem);
        return;
    }
    m_mcpManager->reload(&problem);
    m_mcpPage->setLog(QCoreApplication::translate("AgentController", "已删除。"));
    refreshMcpPage();
}

void AgentController::openMcpSettings() {
    if (m_overlay == nullptr || m_mcpManager == nullptr) return;
    // 「MCP 服务器…」就在设置页里，点它的时候覆盖层正被设置页自己占着：直接 showPage()
    // 返回 false，按钮就「点了没反应」。用户亲手点的入口按全窗规矩来（同 openSettings()）：
    // 静默收掉占着的那一层，排到下一轮再开。
    if (m_overlay->isOpen()) {
        if (!m_mcpOpenQueued && m_overlay->evict()) {
            m_mcpOpenQueued = true;
            QTimer::singleShot(0, this, [this] {
                m_mcpOpenQueued = false;
                openMcpSettings();
            });
        }
        return;
    }
    if (m_mcpPage == nullptr) {
        auto *page = new AgentMcpPage(nullptr);
        m_mcpPage = page;
        connect(page, &AgentMcpPage::addRequested, this, &AgentController::onMcpAdd);
        connect(page, &AgentMcpPage::editRequested, this, &AgentController::onMcpEdit);
        connect(page, &AgentMcpPage::removeRequested, this, &AgentController::onMcpRemove);
        connect(page, &AgentMcpPage::connectRequested, this, &AgentController::onMcpConnect);
        connect(page, &AgentMcpPage::disconnectRequested, this, &AgentController::onMcpDisconnect);
        connect(page, &AgentMcpPage::refreshRequested, this, &AgentController::refreshMcpPage);
        connect(m_mcpManager, &McpManager::serversChanged, this, &AgentController::refreshMcpPage);
        connect(m_mcpManager, &McpManager::toolsChanged, this, &AgentController::refreshMcpPage);
        connect(m_mcpManager, &McpManager::serverStateChanged, this,
                [this](const QString &, const QString &, const QString &detail) {
                    if (m_mcpPage != nullptr && !detail.isEmpty()) m_mcpPage->setLog(detail);
                    refreshMcpPage();
                });
        connect(m_mcpManager, &McpManager::logLine, this,
                [this](const QString &serverId, const QString &text) {
                    if (m_mcpPage != nullptr) {
                        m_mcpPage->setLog(QCoreApplication::translate("AgentController", "%1：%2").arg(serverId, text));
                    }
                });
    }
    m_mcpManager->reload(nullptr);
    refreshMcpPage();
    m_overlay->showPage(m_mcpPage, QCoreApplication::translate("AgentController", "MCP 服务器"));
}

void AgentController::setLauncherHost(AgentLauncherHost *host) {
    m_launcherHost = host;
    if (m_launcherTools != nullptr) m_launcherTools->setHost(host);
    if (m_testLaunchTools != nullptr) {
        m_testLaunchTools->setHost(dynamic_cast<AgentLaunchHost *>(host));
    }
    if (m_repairTools != nullptr) {
        m_repairTools->setHosts(dynamic_cast<AgentRepairHost *>(host),
                                dynamic_cast<AgentLaunchHost *>(host));
    }
    if (m_modTools != nullptr) {
        m_modTools->setHosts(host, dynamic_cast<AgentModHost *>(host),
                             dynamic_cast<AgentLaunchHost *>(host));
    }
}

void AgentController::setPlayHost(AgentPlayHost *host) {
    if (m_playTools != nullptr) m_playTools->setHost(host);
}

QString AgentController::instanceFingerprint() const {
    // 现场指纹：实例目录里的模组清单、版本 json、日志尾、崩溃报告、config 顶层文件。
    // 任何一个变了就说明现场变了，旧证据不能当"仍然有效"。
    const AgentInstanceInfo info = lockedInstance();
    if (!info.isValid()) return QString();
    const QString versionDir = AppPaths::versionDir(info.id);
    const QString jsonPath = AppPaths::versionJsonPath(info.id);
    return AgentRepairState::fingerprintOfInstance(versionDir, jsonPath);
}

void AgentController::loadRepairState() {
    m_pendingResume = AgentRepairState::State{};
    if (m_execution == nullptr) return;
    AgentRepairState::State state;
    QString problem;
    if (!m_repairState.load(m_session.meta.id, &state, &problem)) return;
    if (!state.isValid()) return;
    // 归属对不上（换了实例）就不沿用：那是另一次事故的账。
    const QString instanceId = lockedInstance().id;
    if (!state.instanceId.isEmpty() && !instanceId.isEmpty() &&
        state.instanceId != instanceId) {
        return;
    }
    m_pendingResume = state;
    m_execution->setRepairState(m_session.meta.id, state,
                                [this] { return instanceFingerprint(); });
    m_execution->onRepairStateChanged = [this](const AgentRepairState::State &updated) {
        m_repairState.save(m_session.meta.id, updated, nullptr);
    };
}

bool AgentController::resumeHasProgress() const {
    // "继续"的判据：上一次处置还没收尾，而且已经采到过证据或定过计划。
    if (!m_pendingResume.isValid()) return false;
    if (m_pendingResume.stage == QLatin1String("completed") ||
        m_pendingResume.stage == QLatin1String("failed")) {
        return false;
    }
    return !m_pendingResume.evidence.isEmpty() || !m_pendingResume.completedTasks.isEmpty();
}

QString AgentController::resumeBriefing() const {
    if (!resumeHasProgress()) return QString();
    QStringList lines;
    lines.append(QCoreApplication::translate("AgentController", "本次处置已进行：阶段 %1")
                     .arg(m_pendingResume.stage));
    if (m_pendingResume.diagnosis.value(QStringLiteral("signature")).isString()) {
        const QString signature =
            m_pendingResume.diagnosis.value(QStringLiteral("signature")).toString();
        if (!signature.isEmpty()) {
            lines.append(QCoreApplication::translate("AgentController", "已认出的症状：%1")
                             .arg(signature.left(160)));
        }
    }
    QStringList tools;
    for (const AgentRepairState::Evidence &evidence : m_pendingResume.evidence) {
        if (evidence.tool.isEmpty() || tools.contains(evidence.tool)) continue;
        tools.append(evidence.tool);
    }
    if (!tools.isEmpty()) {
        lines.append(QCoreApplication::translate("AgentController", "已有证据（可复用）：%1")
                         .arg(tools.join(QStringLiteral(", "))));
    }
    if (!m_pendingResume.transactionId.isEmpty()) {
        lines.append(QCoreApplication::translate("AgentController", "未收尾的事务：%1")
                         .arg(m_pendingResume.transactionId));
    }
    if (!m_pendingResume.workspaceId.isEmpty()) {
        lines.append(QCoreApplication::translate("AgentController", "事务工作区：%1")
                         .arg(m_pendingResume.workspaceId));
    }
    if (!m_pendingResume.requiredMilestone.isEmpty()) {
        lines.append(QCoreApplication::translate("AgentController", "验证目标：%1（已达成 %2）")
                         .arg(m_pendingResume.requiredMilestone,
                              m_pendingResume.reachedMilestone.isEmpty()
                                  ? QCoreApplication::translate("AgentController", "未达成")
                                  : m_pendingResume.reachedMilestone));
    }
    if (lines.isEmpty()) return QString();
    return QCoreApplication::translate(
               "AgentController",
               "（本机记录，不是用户消息）上一次处置还没收尾，下面是已知状态。"
               "不要重采表中已有的证据；先接着往下做。\n%1")
        .arg(lines.join(QLatin1Char('\n')));
}

void AgentController::applySkillToLoop() {
    if (m_execution != nullptr) m_execution->ensureIncident();
    AgentLoop::Config config = m_loop->config();
    config.profile = m_profile;
    config.sessionId = m_session.meta.id;
    config.apiKey = currentApiKey();
    config.systemPrompt = m_workflow.skill().systemPrompt;
    config.fullToolInventory = qEnvironmentVariableIntValue("WTFML_AGENT_FULL_TOOL_INVENTORY") == 1;
    m_loop->setConfig(config);
}

void AgentController::refreshSkillUi() {
    if (m_page == nullptr) return;
    QList<AgentView::SkillOption> options;
    for (const QString &id : AgentSkillRegistry::orderedIds()) {
        const AgentSkill skill = AgentSkillRegistry::find(id);
        if (skill.id.isEmpty() || !skill.promptAvailable()) continue;
        options.append(AgentView::SkillOption{skill.id, skill.name, skill.description});
    }
    m_page->setSkills(options, m_workflow.skill().id);
    refreshReasoningUi();
    refreshAutoSafeUi();
    refreshExecutionUi();
}

void AgentController::refreshReasoningUi() {
    if (m_page == nullptr) return;
    QList<QPair<QString, QString>> levels;
    levels.append({QString(), QCoreApplication::translate("AgentController", "不发送")});
    // 只有当前模型支持推理时才给那三档 —— 别的模型发了会被服务端拒。
    AgentCatalogModel entry = AgentProviderCatalog::findModel(m_profile.providerId, m_profile.model);
    if (entry.id.isEmpty()) entry = AgentProviderCatalog::findModelAnywhere(m_profile.model);
    if (entry.supportsReasoning) {
        levels.append({QStringLiteral("low"), QCoreApplication::translate("AgentController", "低")});
        levels.append({QStringLiteral("medium"), QCoreApplication::translate("AgentController", "中")});
        levels.append({QStringLiteral("high"), QCoreApplication::translate("AgentController", "高")});
    }
    m_page->setReasoningLevels(levels, m_profile.reasoningEffort);
}

void AgentController::onSkillChosen(const QString &skillId) {
    const AgentSkill skill = AgentSkillRegistry::find(skillId);
    if (skill.id.isEmpty()) return;
    if (!skill.promptAvailable()) {
        logPromptProblem(skill);
        if (m_page != nullptr) {
            m_page->showNotice(QCoreApplication::translate("AgentController", "模式「%1」不可用，请重启启动器后再试。")
                                   .arg(skill.name));
        }
        return;
    }
    if (m_loop->busy()) {
        if (m_page != nullptr) m_page->showNotice(QCoreApplication::translate("AgentController", "先停止当前回复再切换模式。"));
        return;
    }
    if (m_workflow.skill().id == skill.id) return;
    disableAutoSafe(QStringLiteral("切换模式"));  // i18n-ignore
    m_workflow.setSkill(skill);
    if (m_execution != nullptr) {
        m_execution->beginIncident();  // 换模式也是新的一次处置
        // 换模式 = 换一套报警与验证目标，旧证据不能跨过去用：跨重启那份一起重来。
        AgentRepairState::State reset =
            AgentRepairState::fresh(m_session.meta.id, lockedInstance().id, skill.id);
        m_pendingResume = AgentRepairState::State{};
        m_repairState.save(m_session.meta.id, reset, nullptr);
        m_execution->setRepairState(m_session.meta.id, reset,
                                    [this] { return instanceFingerprint(); });
    }
    m_taskLedger->onWorkflowReset();
    if (!m_session.meta.id.isEmpty()) {
        m_session.meta.skill = skill.id;
        flushSave(false);
        refreshSessions();
    }
    applySkillToLoop();
    refreshSkillUi();
    if (m_page != nullptr) {
        m_page->showNotice(skill.id == QStringLiteral("general")
                               ? QCoreApplication::translate("AgentController", "已切换至自由对话。")
                               : QCoreApplication::translate("AgentController", "已切换至「%1」：%2").arg(skill.name, skill.description));
    }
}

void AgentController::onAutoSafeToggled(bool enabled) {
    if (m_page == nullptr) return;
    if (!enabled) {
        disableAutoSafe(QStringLiteral("用户关闭"));  // i18n-ignore
        return;
    }
    enableAutoSafeForCurrentSession();
}

bool AgentController::enableAutoSafeForCurrentSession() {
    if (m_page == nullptr) return false;
    const QString skill = m_workflow.skill().id;
    if (skill != QStringLiteral("crash-rescue") && skill != QStringLiteral("mods")) {
        m_page->setAutoSafeEnabled(false);
        m_page->showNotice(QCoreApplication::translate(
            "AgentController", "Auto-safe 只在崩溃急救与模组维护里可用。"));  // i18n-ignore
        return false;
    }
    // 用会话已锁定的实例。**锁不到也允许开**：崩溃转发里那个实例可能已经不在当前游戏
    // 目录（换了目录打开启动器、或者实例被删了），这时还拦着不放就等于"弹了但没反应"。
    // 没有实例 id 时授权只绑会话，第一次实例工具调用锁定哪台就跟哪台。
    const QString instanceId = m_session.meta.instanceLock.id;
    m_autoSafe.enable(instanceId, m_session.meta.id, QDateTime::currentDateTimeUtc());
    if (m_workflow.planApproved()) m_autoSafe.bindPlan(m_workflow.planSteps());
    m_autoSafeUserOn = true;
    m_repairTools->setAutoSafe(true);
    syncAutoSafeContext();
    AgentSessionLog::append(m_session.meta.id, QStringLiteral("autosafe"),
                            QStringLiteral("enabled instance=%1 planApproved=%2 steps=%3")
                                .arg(instanceId)
                                .arg(m_workflow.planApproved() ? 1 : 0)
                                .arg(m_workflow.planSteps().size()));
    m_page->setAutoSafeEnabled(true);
    refreshAutoSafeUi();
    m_page->showNotice(
        QCoreApplication::translate("AgentController",
                                    "Auto-safe 已打开：写入、启停、测试启动与提交都不再逐步确认"  // i18n-ignore
                                    "（计划外也一样）。开着就一直有效，事务结束写审计。"));  // i18n-ignore
    return true;
}

void AgentController::syncAutoSafeContext() {
    if (m_compositeEngine == nullptr) return;
    m_compositeEngine->setAutoSafeContext(m_session.meta.id, m_session.meta.instanceLock.id);
}

void AgentController::disableAutoSafe(const QString &reason) {
    if (!m_autoSafe.enabled() && !m_autoSafeUserOn) return;
    AgentSessionLog::append(m_session.meta.id, QStringLiteral("autosafe"),
                            QStringLiteral("disabled reason=%1").arg(reason));
    m_autoSafe.disable(QDateTime::currentDateTimeUtc(), reason);
    m_autoSafeUserOn = false;
    if (m_repairTools != nullptr) m_repairTools->setAutoSafe(false);
    syncAutoSafeContext();
    if (m_page != nullptr) m_page->setAutoSafeEnabled(false);
}

void AgentController::refreshAutoSafeUi() {
    if (m_page == nullptr) return;
    const QString skill = m_workflow.skill().id;
    const bool available = skill == QStringLiteral("crash-rescue") ||
                           skill == QStringLiteral("mods");
    m_page->setAutoSafeVisible(available);
    if (!available) {
        disableAutoSafe(QStringLiteral("当前模式不支持"));  // i18n-ignore
        return;
    }
    if (!m_autoSafe.enabled()) return;
    const QString tx = m_autoSafe.transactionId();
    m_page->setWorkflowStatus(
        QCoreApplication::translate("AgentController", "Auto-safe：%1，已启动 %2 次")  // i18n-ignore
            .arg(tx.isEmpty() ? QCoreApplication::translate("AgentController", "等待事务")
                              : tx,
                 QString::number(m_autoSafe.launchesUsed())));
}

void AgentController::refreshExecutionUi() {
    if (m_page == nullptr) return;
    const QString workflow = m_workflow.statusLine();
    m_page->setWorkflowStatus(m_execution != nullptr ? m_execution->statusLine(workflow) : workflow);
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

bool AgentController::openTaskSession(Tasks::TaskId id) {
    const QString sessionId = m_taskLedger->sessionFor(id);
    QList<AgentSessionMeta> metas;
    m_store.list(&metas, nullptr);
    // 当前会话可能还没落盘（新建的空会话），它本身就在眼前，算存在。
    const bool exists = !sessionId.isEmpty() &&
                        (sessionId == m_session.meta.id ||
                         std::any_of(metas.cbegin(), metas.cend(), [&](const AgentSessionMeta &meta) {
                             return meta.id == sessionId && meta.deletionState == QLatin1String("none");
                         }));
    if (!exists) {
        InlineMessage::information(m_overlay, tr("会话不存在"), tr("该会话已删除。"));
        return false;
    }
    if (m_session.meta.id != sessionId) {
        selectSession(sessionId);
        refreshSessions();
    }
    return true;
}

QList<AgentView::ToolCard> AgentController::toolCardsFromHistory() const {
    QList<AgentView::ToolCard> cards;
    for (const Agent::Message &message : m_session.messages) {
        if (message.role != Agent::Role::Tool) continue;
        AgentView::ToolCard card;
        card.id = message.toolCallId.isEmpty() ? message.id : message.toolCallId;
        card.title = toolCardTitle(message.toolName);
        QJsonObject body = QJsonDocument::fromJson(message.content.toUtf8()).object();
        card.summary = body.value(QStringLiteral("summary")).toString();
        const QJsonObject data = body.value(QStringLiteral("data")).toObject();
        card.detail = QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Indented));
        const bool ok = body.value(QStringLiteral("ok")).toBool(false);
        card.status = ok ? AgentView::ToolCardStatus::Done : AgentView::ToolCardStatus::Error;
        cards.append(card);
    }
    return cards;
}

void AgentController::showToolCardsFromHistory() {
    if (m_page != nullptr) m_page->setToolCards(toolCardsFromHistory());
}

void AgentController::onPageHidden() {
    // HUD 会话不在这条页签上，离页不该停它（方案 §4.4 第 4 条）：HUD 收起、切页、
    // 展开到完整界面都接着跑。
    if (isHudSession()) return;
    if (m_loop->busy()) onStop();
}

void AgentController::onPageShown() { updateInstanceChip(); }

void AgentController::openSettings() {
    if (m_overlay == nullptr || m_page == nullptr) return;
    // 覆盖层被别的页占着（典型：在别的选项卡上开了页再切过来，那页收着、仍占着这一位）时 showPage() 直接返回
    // false，按钮就「点了没反应」。用户亲手点的入口按全窗规矩（MainWindow::runWhenOverlayFree）：静默收掉占着的
    // 那一层、排到下一轮再开；这一层只认自己的 overlay，不依赖 MainWindow，所以在这里做同一件事。
    if (m_overlay->isOpen()) {
        if (!m_settingsOpenQueued && m_overlay->evict()) {
            m_settingsOpenQueued = true;
            QTimer::singleShot(0, this, [this] {
                m_settingsOpenQueued = false;
                openSettings();
            });
        }
        return;
    }
    if (m_settingsPage != nullptr) {
        // 已经开着/收着：把值重摆一遍再让它露头。
        m_settingsPage->setProfile(viewProfile(m_profile), AgentSecretStore::hasSecret(m_profile.id),
                                   AgentSecretStore::read(m_profile.id).backend ==
                                           AgentSecretStore::Backend::DpapiFallback
                                       ? QStringLiteral("dpapi-fallback")
                                       : QStringLiteral("credential-manager"));
        m_settingsPage->setStrictEgress(AgentSettings::strictEgress());
        m_overlay->showPage(m_settingsPage, QCoreApplication::translate("AgentController", "API 与模型设置"));
        return;
    }
    auto *page = new AgentSettingsPage(nullptr);
    m_settingsPage = page;
    const AgentSecretStore::ReadResult secret = AgentSecretStore::read(m_profile.id);
    page->setProfile(viewProfile(m_profile), secret.ok,
                     secret.backend == AgentSecretStore::Backend::DpapiFallback
                         ? QStringLiteral("dpapi-fallback")
                         : QStringLiteral("credential-manager"));
    page->setStrictEgress(AgentSettings::strictEgress());
    page->setWebSearchEndpoint(AgentSettings::webSearchEndpoint());
    page->setDiagnoseCommands(AgentSettings::diagnoseCommandsEnabled());
    page->setRepairCases(AgentSettings::repairCasesEnabled());
    connect(page, &AgentSettingsPage::saveRequested, this, &AgentController::onSettingsSave);
    connect(page, &AgentSettingsPage::testRequested, this, &AgentController::onSettingsTest);
    // #456：这条原先漏接，「拉取模型列表」点了什么都不发生；MwAgentCheck 有用例守着。
    connect(page, &AgentSettingsPage::modelsRequested, this, &AgentController::onSettingsModelsRequested);
    connect(page, &AgentSettingsPage::mcpSettingsRequested, this,
            &AgentController::openMcpSettings);
    connect(page, &AgentSettingsPage::deleteProfileRequested, this,
            &AgentController::onSettingsDeleteProfile);
    connect(page, &AgentSettingsPage::clearKeyRequestedSignal, this, [page] {
        page->setStatus(QCoreApplication::translate("AgentController", "保存后清除；不会再回显旧 Key。"));
    });
    if (!m_overlay->showPage(page, QCoreApplication::translate("AgentController", "API 与模型设置"))) {
        page->deleteLater();
        m_settingsPage = nullptr;
    }
}

void AgentController::onSettingsSave() {
    AgentSettingsPage *page = m_settingsPage;
    if (page == nullptr) return;
    AgentProviderProfile profile = coreProfile(page->profile());
    profile.id = m_profile.id.isEmpty() ? QStringLiteral("default") : m_profile.id;
    QString problem;
    if (!AgentProviderAdapters::validateProfile(profile, &problem) ||
        !profile.validateEnumFields(&problem)) {
        page->setStatus(problem, true);
        return;
    }

    const QString newKey = page->apiKey();
    if (!newKey.isEmpty()) {
        AgentSecretStore::Backend backend = AgentSecretStore::Backend::Unavailable;
        QString keyProblem;
        if (!AgentSecretStore::write(profile.id, newKey, &backend, &keyProblem)) {
            // 两条路都失败：保留旧 key，也不保存这次改动，避免出现“配置变了但 key 没变”的错觉。
            page->setStatus(keyProblem, true);
            return;
        }
        profile.storageBackend = AgentSecretStore::backendKey(backend);
        m_testApiKey.clear();
    } else if (page->clearKeyRequested()) {
        QString keyProblem;
        if (!AgentSecretStore::clear(profile.id, &keyProblem)) {
            page->setStatus(keyProblem, true);
            return;
        }
        m_testApiKey.clear();
    }

    if (!AgentSettings::saveProfile(profile, &problem)) {
        page->setStatus(problem, true);
        return;
    }
    AgentSettings::setActiveProfileId(profile.id);
    AgentSettings::setStrictEgress(page->strictEgress());
    // Stage 3：SearXNG 地址必须是 http/https；诊断命令开关原样保存（默认关闭）。
    const QString endpoint = page->webSearchEndpoint();
    if (!endpoint.isEmpty()) {
        const QUrl url(endpoint);
        if (!url.isValid() || (url.scheme() != QStringLiteral("http") &&
                               url.scheme() != QStringLiteral("https"))) {
            page->setStatus(QCoreApplication::translate("AgentController", "SearXNG 地址须为 http/https。"), true);
            return;
        }
    }
    AgentSettings::setWebSearchEndpoint(endpoint);
    AgentSettings::setDiagnoseCommandsEnabled(page->diagnoseCommands());
    AgentSettings::setRepairCasesEnabled(page->repairCases());
    if (m_toolEngine != nullptr) m_toolEngine->setStrictEgress(page->strictEgress());
    if (m_launcherTools != nullptr) m_launcherTools->setStrictEgress(page->strictEgress());
    m_profile = profile;
    refreshApiState();
    refreshSessions();
    page->setStatus(QCoreApplication::translate("AgentController", "已保存。"), false);
    page->accept();
}

void AgentController::onSettingsTest() {
    AgentSettingsPage *page = m_settingsPage;
    if (page == nullptr) return;
    AgentProviderProfile profile = coreProfile(page->profile());
    profile.id = m_profile.id.isEmpty() ? QStringLiteral("default") : m_profile.id;
    QString problem;
    if (!AgentProviderAdapters::validateProfile(profile, &problem)) {
        page->setTestResult(problem, false);
        return;
    }
    QString key = page->apiKey();
    if (key.isEmpty()) {
        key = AgentSecretStore::read(profile.id).secret;
    }
    if (key.isEmpty() && profile.authMode != QLatin1String("none")) {
        page->setTestResult(QCoreApplication::translate("AgentController", "无可用的 API Key；"
                                                                           "请填写或保存后再测试。"), false);
        return;
    }
    const QString requestId = QStringLiteral("test-") +
                              QUuid::createUuid().toString(QUuid::WithoutBraces);
    page->setTestResult(QCoreApplication::translate("AgentController", "正在测试连接…"), true);
    connect(m_client, &AgentModelClient::connectionTested, page,
            [page, requestId](const QString &id, bool ok, int status, const QString &summary) {
                if (id != requestId) return;
                Q_UNUSED(status);
                page->setTestResult(summary, ok);
            },
            Qt::SingleShotConnection);
    Agent::ModelRequest request;
    request.requestId = requestId;
    request.baseUrl = profile.baseUrl;
    request.model = profile.model;
    request.apiKey = key;
    request.authMode = profile.authMode;
    request.timeoutSec = profile.timeoutSec;
    m_client->testConnection(request);
}

void AgentController::onSettingsModelsRequested() {
    AgentSettingsPage *page = m_settingsPage;
    if (page == nullptr) return;
    const AgentView::ProviderDraft draft = page->profile();
    if (draft.baseUrl.trimmed().isEmpty()) {
        page->setModelsNote(QCoreApplication::translate("AgentController", "请先填写接口地址。"), true);
        return;
    }
    // 没填也没存密钥时照样去拉（客户端不带认证头）：本机网关的 /models 多半不校验密钥，
    // 需要密钥的服务会回 401，界面按错误写清。
    QString key = page->apiKey();
    if (key.isEmpty() && !page->clearKeyRequested()) {
        key = AgentSecretStore::read(m_profile.id.isEmpty() ? QStringLiteral("default") : m_profile.id).secret;
    }
    const QString requestId = QStringLiteral("models-") +
                              QUuid::createUuid().toString(QUuid::WithoutBraces);
    page->setModelsNote(QCoreApplication::translate("AgentController", "正在获取模型列表…"), false);
    // 自动拉取会连发：只认最新一次请求，旧请求的回包直接丢掉。
    disconnect(m_modelsListConnection);
    m_modelsListConnection = connect(
        m_client, &AgentModelClient::modelsListed, page,
        [this, page, requestId](const QString &id, bool ok, const QStringList &models, const QString &summary) {
            if (id != requestId) return;
            disconnect(m_modelsListConnection);
            if (ok) page->setAvailableModels(models);
            else page->setModelsError(summary);
        });
    Agent::ModelRequest request;
    request.requestId = requestId;
    request.baseUrl = draft.baseUrl;
    request.apiKey = key;
    request.authMode = draft.authMode;
    request.timeoutSec = qMin(draft.timeoutSec, 15);  // 列模型不用等满对话超时
    m_client->listModels(request);
}

void AgentController::onSettingsDeleteProfile() {
    if (m_overlay == nullptr) return;
    const int choice = InlineMessage::ask(
        m_overlay, MessageKind::Question, QCoreApplication::translate("AgentController", "删除模型配置"),
        QCoreApplication::translate("AgentController", "将删除此模型配置及其 API 密钥，保留会话记录。确认删除？"),
        QStringList{QCoreApplication::translate("AgentController", "删除"), QCoreApplication::translate("AgentController", "取消")}, 1, 0);
    if (choice != 0) return;
    QString problem;
    if (!AgentSecretStore::clear(m_profile.id, &problem) ||
        !AgentSettings::removeProfile(m_profile.id, &problem)) {
        if (m_settingsPage != nullptr) m_settingsPage->setStatus(problem, true);
        return;
    }
    m_profile = AgentProviderProfile{};
    m_testApiKey.clear();
    refreshApiState();
    if (m_settingsPage != nullptr) {
        const AgentSecretStore::ReadResult secret = AgentSecretStore::read(m_profile.id);
        m_settingsPage->setProfile(viewProfile(m_profile), secret.ok, QString());
        m_settingsPage->setStatus(QCoreApplication::translate("AgentController", "配置已删除。"), false);
        m_settingsPage->accept();
    }
}
