/**
 * @file AgentControllerSkills.cpp
 * @brief `AgentController` 的技能切换、Auto-safe 与执行状态投影（见 .hpp）。
 *
 * 技能决定系统提示与工具白名单；Auto-safe 除启动游戏之外都能开，打开后隔离副本内的修改与
 * 测试启动不再逐步确认，改动落到原实例之前仍确认一次提交。开关只活在这次对话里：换模式、
 * 换会话、换实例、关窗才关，事务收尾不关。
 */

#include "AgentController.hpp"

#include "AgentPage.hpp"

#include "AgentControllerInternals.hpp"

#include "agent/AgentContextCompactor.hpp"
#include "agent/AgentPlayToolEngine.hpp"
#include "agent/AgentRepairToolEngine.hpp"
#include "agent/AgentSessionLog.hpp"
#include "agent/AgentSessionStateBlock.hpp"
#include "agent/AgentSkill.hpp"

#include "AgentViewTypes.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QPair>

#include <utility>

using namespace AgentControllerInternals;

void AgentController::updateLongConversationHint() {
    if (m_page == nullptr) return;
    const bool compacted = AgentContextCompactor::State::fromJson(m_session.summary).valid();
    m_page->setLongConversationHint(compacted || m_lastContextPercent >= kLongConversationPercent);
}

void AgentController::applySkillToLoop() {
    // #317 E3：只剩一种会话。每次发送前按当前设置刷新一次白名单（`command.diagnose` /
    // `web.*` 两个按配置下发的例外）；同 id 时 `setSkill()` 只换定义，不重置工作流。
    const AgentSkill refreshed = AgentSkillRegistry::find(QStringLiteral("general"));
    if (refreshed.promptAvailable()) m_workflow.setSkill(refreshed);
    if (m_execution != nullptr) {
        m_execution->setSessionId(m_session.meta.id);
        m_execution->ensureIncident();
    }
    AgentLoop::Config config = m_loop->config();
    config.profile = m_profile;
    config.sessionId = m_session.meta.id;
    config.apiKey = currentApiKey();
    config.systemPrompt = m_workflow.skill().systemPrompt;
    config.commonPromptLength = m_workflow.skill().commonPromptLength;
    // 已核实内置声明的单次输出硬上限（0 = 未知）。只认当前 baseUrl 精确匹配到的厂商目录条目；
    // length 重发用它当候选上限，用户手调、接口给过或目录没有时按 profile.maxOutput（AgentLoop 内部判断）。
    const AgentCatalogProvider matchedProvider = AgentProviderCatalog::matchBaseUrl(m_profile.baseUrl);
    config.declaredMaxOutput = matchedProvider.id.isEmpty()
                                   ? 0
                                   : AgentProviderCatalog::findModel(matchedProvider.id, m_profile.model).maxOutput;
    m_loop->setConfig(config);
    const AgentContextCompactor::State compaction =
        AgentContextCompactor::State::fromJson(m_session.summary);
    m_loop->setCompaction(compaction);
    // 压缩过的会话里 skill 正文可能已经被摘要掉：`skill.load` 同参再加载不再回去重（#317 E1）。
    if (m_execution != nullptr) m_execution->setCompacted(compaction.valid());
}

void AgentController::refreshChipBar() {
    if (m_page == nullptr) return;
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

void AgentController::beginCrashIncidentForTest(const QString &crashKey) {
    if (m_loop != nullptr && m_loop->busy()) return;
    startIncident(AgentRepairState::Reason::kNewCrash, crashKey);
    m_pendingAttachSkills << QStringLiteral("crash-rescue") << QStringLiteral("repair-plan");
    applySkillToLoop();
    refreshChipBar();
}

void AgentController::setPermissionMode(AgentPermissionMode mode) {
    AgentSettings::setPermissionMode(mode);
    const bool changed = m_permissionMode != mode;
    m_permissionMode = mode;
    syncAutoSafeForPermissionMode();
    AgentSessionLog::append(m_session.meta.id, QStringLiteral("permission"),
                            QStringLiteral("mode=%1").arg(AgentSettings::permissionModeKey(mode)));
    refreshAutoSafeUi();
    if (changed) emit permissionModeChanged(mode);
}

void AgentController::onAutoSafeToggled(bool enabled) {
    // E4 过渡接线：智能体页胶囊在 E5 正式换成三档菜单，此处暂映射到 auto / ask。
    setPermissionMode(enabled ? AgentPermissionMode::Auto : AgentPermissionMode::Ask);
}

void AgentController::syncAutoSafeForPermissionMode() {
    if (m_compositeEngine != nullptr) m_compositeEngine->setPermissionMode(m_permissionMode);
    if (m_playTools != nullptr) m_playTools->setPermissionMode(m_permissionMode);
    const QString sessionId = m_session.meta.id;
    const QString instanceId = m_session.meta.instanceLock.id;
    if (m_permissionMode == AgentPermissionMode::Ask) {
        if (m_autoSafe.enabled()) {
            m_autoSafe.disable(QDateTime::currentDateTimeUtc(),
                               QStringLiteral("permission-mode-ask"));
        }
        syncAutoSafeContext();
        return;
    }
    // auto / full 档下 Auto-safe 常开，负责事务绑定与 audit.json 审计。
    if (m_autoSafe.enabled()) {
        if (m_autoSafe.sessionId().isEmpty() && !sessionId.isEmpty()) {
            m_autoSafe.adoptSession(sessionId);
        }
        if (m_autoSafe.instanceId().isEmpty() && !instanceId.isEmpty()) {
            m_autoSafe.adoptInstance(instanceId);
        }
        const bool sessionMismatch = m_autoSafe.sessionId() != sessionId;
        const bool instanceMismatch = !m_autoSafe.instanceId().isEmpty() &&
                                      m_autoSafe.instanceId() != instanceId;
        if (sessionMismatch || instanceMismatch) {
            m_autoSafe.enable(instanceId, sessionId, QDateTime::currentDateTimeUtc());
        }
    } else {
        m_autoSafe.enable(instanceId, sessionId, QDateTime::currentDateTimeUtc());
    }
    const QPair<QString, QString> transaction = incidentTransaction();
    if (m_autoSafe.transactionId() != transaction.first ||
        m_autoSafe.workspaceId() != transaction.second) {
        m_autoSafe.bindTransaction(transaction.first, transaction.second);
    }
    syncAutoSafeContext();
}

void AgentController::syncAutoSafeContext() {
    if (m_compositeEngine == nullptr) return;
    m_compositeEngine->setAutoSafeContext(m_session.meta.id, m_session.meta.instanceLock.id);
}

QPair<QString, QString> AgentController::incidentTransaction() const {
    if (m_execution == nullptr) return {};
    const QString ws =
        AgentRepairState::transactionWorkspace(m_execution->repairState(), m_transactions,
                                              lockedInstance().id);
    if (ws.isEmpty()) return {};
    return {m_execution->repairState().transactionId, ws};
}

QString AgentController::stateBlockForCompaction() const {
    AgentSessionStateBlock::Input input;
    const AgentInstanceLock &lock = m_session.meta.instanceLock;
    input.instanceId = lock.id;
    input.instanceName = lock.name;
    input.skillId = m_workflow.skill().id;
    const QPair<QString, QString> transaction = incidentTransaction();
    input.transactionId = transaction.first;
    input.workspaceId = transaction.second;
    if (m_execution != nullptr) {
        const AgentRepairState::State state = m_execution->repairState();
        input.planApproved = state.plan.approved;
        input.planSteps = int(state.plan.steps.size());
        input.planExecuted = state.plan.executedSteps;
        input.planFailed = state.plan.failedSteps;
        input.writes = state.writes;
        input.resolvedProjects = state.resolvedProjects;
        input.loadedSkills = state.loadedSkills;
        input.evidenceIds = m_execution->evidenceIds();
        input.sealedCalls = m_execution->sealedSignatures();
    }
    return AgentSessionStateBlock::render(input);
}

void AgentController::startIncident(const char *reason, const QString &crashKey) {
    m_pendingNewCrashKey.clear();
    // 新处置只清空旧事务绑定，不关闭 Auto-safe：授权常驻状态由全局权限档决定。
    if (m_autoSafe.enabled()) {
        m_autoSafe.bindTransaction(QString(), QString());
    }
    m_workflow.reset();
    m_taskLedger->onWorkflowReset();
    if (m_execution != nullptr) m_execution->beginIncident();
    // 盘上也要有一份新的：没有它，读回来的是上一次处置的证据与事务引用。
    AgentRepairState::State state = AgentRepairState::fresh(
        m_session.meta.id, lockedInstance().id, m_workflow.skill().id, QString::fromLatin1(reason));
    state.crashKey = crashKey;
    // 写入流水与认领记录是「这个会话动过盘上的什么」：换一次事故不撤销那些文件，照旧带着。
    if (m_execution != nullptr) {
        AgentRepairState::carryOverSessionWrites(&state, m_execution->repairState());
    }
    saveRepairState(state);
    loadRepairState();
    syncAutoSafeForPermissionMode();
    refreshAutoSafeUi();
}

void AgentController::resumeIncident() {
    m_pendingNewCrashKey.clear();
    // 切回已有会话：清内存账本，按当前权限档重绑 Auto-safe 到新会话/实例，不关闭它。
    const AgentSkill skill = usableSkill(m_session.meta.skill);
    m_workflow.setSkill(skill);
    // 旧会话里的 `crash-rescue` / `play` 读回来都落到 general；顺手把盘上的值改过来。
    m_session.meta.skill = skill.id;
    m_taskLedger->onWorkflowReset();
    if (m_execution != nullptr) m_execution->beginIncident();  // 换会话 = 新的一次故障处置
    loadRepairState();
    syncAutoSafeForPermissionMode();
}

void AgentController::onCrashDetectedInSession(const QString &crashKey, bool isNew) {
    if (isNew) {
        m_pendingNewCrashKey = crashKey;
        return;
    }
    // 首次发现崩溃：执行控制器已经把 crash-rescue / repair-plan 附在那条工具结果上，
    // 系统提示与工具列表不变；这里只出通知（#317 E3）。
    if (m_page != nullptr) {
        m_page->showNotice(AgentExecutionController::crashNoticeText(false));
    }
}

void AgentController::applyPendingNewCrash() {
    if (m_pendingNewCrashKey.isEmpty()) return;
    const QString nextKey = std::exchange(m_pendingNewCrashKey, QString());
    if (m_loop == nullptr || m_loop->state() != AgentLoop::State::Completed) return;
    // 本处置仍有活动事务（工作区没提交也没回滚）时不自动开始新处置、不出通知。
    if (!incidentTransaction().first.isEmpty()) return;
    startIncident(AgentRepairState::Reason::kNewCrash, nextKey);
    // 下一条用户消息带上崩溃手册：本回合的上下文已经翻篇（#317 E3）。
    m_pendingAttachSkills << QStringLiteral("crash-rescue") << QStringLiteral("repair-plan");
    applySkillToLoop();
    flushSave(false);
    refreshChipBar();
    if (m_page != nullptr) {
        m_page->showNotice(AgentExecutionController::crashNoticeText(true));
    }
}

void AgentController::applyNewIncidentFromTool() {
    // 只剩一种会话：`workflow.startNewIncident` 只重置处置，不切技能（#317 E3）。
    startIncident(AgentRepairState::Reason::kUserNewProblem);
    applySkillToLoop();
    flushSave(false);
    refreshChipBar();
    if (m_page != nullptr) {
        m_page->showNotice(QCoreApplication::translate(
            "AgentController", "已按新问题处理；之前的对话保留。"));
    }
}

void AgentController::refreshAutoSafeUi() {
    if (m_page == nullptr) return;
    m_page->setAutoSafeVisible(true);
    if (!m_autoSafe.enabled()) {
        m_page->setAutoSafeEnabled(false);
        refreshExecutionUi();
        return;
    }
    m_page->setAutoSafeEnabled(true);
    const QString tx = m_autoSafe.transactionId();
    QString line =
        QCoreApplication::translate("AgentController", "Auto-safe：%1，已启动 %2 次")  // i18n-ignore
            .arg(tx.isEmpty() ? QCoreApplication::translate("AgentController", "等待事务")
                              : tx,
                 QString::number(m_autoSafe.launchesUsed()));
    // 开着 Auto-safe 时这一行盖住了工作流状态行，急救前缀要跟着带上。
    if (m_execution != nullptr && !m_execution->repairState().crashKey.isEmpty()) {
        line = QCoreApplication::translate("AgentController", "崩溃急救 · %1").arg(line);
    }
    m_page->setWorkflowStatus(line);
}

void AgentController::refreshExecutionUi() {
    if (m_page == nullptr) return;
    QString workflow = m_workflow.statusLine();
    if (!workflow.isEmpty() && m_execution != nullptr &&
        !m_execution->repairState().crashKey.isEmpty()) {
        // 「崩溃急救 · 」看处置是不是从崩溃开始，不再看技能 id（#317 E3）。
        workflow = QCoreApplication::translate("AgentController", "崩溃急救 · %1").arg(workflow);
    }
    m_page->setWorkflowStatus(m_execution != nullptr ? m_execution->statusLine(workflow) : workflow);
}
