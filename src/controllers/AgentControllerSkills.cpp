/**
 * @file AgentControllerSkills.cpp
 * @brief `AgentController` 的会话定义、处置入口（新处置/续接）、Auto-safe 与执行状态投影（见 .hpp）。
 *
 * 只剩一种会话定义（#317 E3）：常驻 core.md + skill 索引，全部内置工具一个白名单，
 * `command.diagnose` / `web.*` 按设置决定下发。Auto-safe 由全局权限档决定，打开后隔离副本内的
 * 修改与测试启动不再逐步确认，改动落到原实例之前仍确认一次提交。它只活在这次会话里：换处置、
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
    // #389：附件 → 请求里那一份。读不到（文件被删、解密失败）就留空，请求构造时降级成占位文本。
    m_attachmentReadNotified = false;
    config.resolveAttachment = [this](const Agent::Attachment &attachment, QString *payload,
                                      QString *problem) {
        const bool ok = attachment.isText()
                            ? m_attachments.text(m_session.meta.id, attachment, payload, problem)
                            : m_attachments.dataUrl(m_session.meta.id, attachment, payload, problem);
        if (!ok && !m_attachmentReadNotified) {
            m_attachmentReadNotified = true;
            if (m_page != nullptr) {
                m_page->showNotice(QCoreApplication::translate(
                    "AgentController", "无法读取附件「%1」，本轮没有发送该附件。").arg(attachment.fileName));
            }
        }
        return ok;
    };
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
    // 压缩过的会话：投影会捡回历史里的 skill 正文，只有没捡回来的才让 `skill.load` 回全文（#317）。
    // 这里在 `setHistory(m_session.messages)` 之前调，按会话消息算。
    if (m_execution != nullptr) {
        m_execution->setCompacted(
            compaction.valid(),
            compaction.valid() ? AgentContextCompactor::skillIdsInContext(m_session.messages)
                               : QStringList{});
    }
}

void AgentController::refreshComposerChips() {
    if (m_page == nullptr) return;
    refreshReasoningUi();
    refreshPermissionModeUi();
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
    refreshComposerChips();
}

void AgentController::setPermissionMode(AgentPermissionMode mode) {
    AgentSettings::setPermissionMode(mode);
    const bool changed = m_permissionMode != mode;
    m_permissionMode = mode;
    syncAutoSafeForPermissionMode();
    AgentSessionLog::append(m_session.meta.id, QStringLiteral("permission"),
                            QStringLiteral("mode=%1").arg(AgentSettings::permissionModeKey(mode)));
    refreshPermissionModeUi();
    // 已经弹出来的那张卡按新档位重算一次：切到自动审批 / 完全访问后能放行的直接放行，
    // 用户不用再手动点一遍（原先切档对挂起的卡毫无作用）。
    resolvePendingApprovalIfAllowed(QStringLiteral("permission-mode"));
    if (changed) emit permissionModeChanged(mode);
}

void AgentController::applyStrictEgress(bool strict) {
    AgentSettings::setStrictEgress(strict);
    if (m_toolEngine != nullptr) m_toolEngine->setStrictEgress(strict);
    if (m_launcherTools != nullptr) m_launcherTools->setStrictEgress(strict);
    if (m_compositeEngine != nullptr) m_compositeEngine->setStrictEgress(strict);
    if (m_playTools != nullptr) m_playTools->setStrictEgress(strict);
    AgentSessionLog::append(m_session.meta.id, QStringLiteral("permission"),
                            QStringLiteral("strictEgress=%1").arg(strict ? QStringLiteral("on")
                                                                         : QStringLiteral("off")));
    refreshPermissionModeUi();
    resolvePendingApprovalIfAllowed(QStringLiteral("strict-egress"));
}

bool AgentController::resolvePendingApprovalIfAllowed(const QString &trigger) {
    if (m_compositeEngine == nullptr || m_loop == nullptr) return false;
    // 只有循环真在等这张卡时才动它：读回来的旧会话里那张卡不在飞，动了只会把卡清掉。
    if (m_loop->state() != AgentLoop::State::AwaitingApproval) return false;
    if (m_session.meta.id.isEmpty() || m_session.pendingApproval.isEmpty()) return false;
    const QString approvalId =
        m_session.pendingApproval.value(QStringLiteral("approvalId")).toString();
    if (approvalId.isEmpty()) return false;
    if (!m_compositeEngine->pendingApprovalAllowsNow(approvalId)) return false;
    AgentSessionLog::append(m_session.meta.id, QStringLiteral("approval"),
                            QStringLiteral("auto-resolved approvalId=%1 trigger=%2")
                                .arg(approvalId, trigger));
    onApproval(true);
    return true;
}

void AgentController::refreshPermissionModeUi() {
    if (m_page == nullptr) return;
    m_page->setPermissionMode(AgentSettings::permissionModeKey(m_permissionMode));
    // 严格外发与权限档正交：自动审批 / 完全访问下它仍把读取与平台查询锁成逐次确认，
    // 页面上必须看得见，否则用户只会以为档位没生效。
    m_page->setStrictEgressHint(AgentSettings::strictEgress());
}

void AgentController::syncAutoSafeForPermissionMode() {
    if (m_compositeEngine != nullptr) m_compositeEngine->setPermissionMode(m_permissionMode);
    if (m_playTools != nullptr) m_playTools->setPermissionMode(m_permissionMode);
    // 执行控制器按同一份档位决定只读工具的追加预算申不申请（#B3）。
    if (m_execution != nullptr) m_execution->setPermissionMode(m_permissionMode);
    const QString sessionId = m_session.meta.id;
    const QString instanceId = m_session.meta.instanceLock.clientId();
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
    m_compositeEngine->setAutoSafeContext(m_session.meta.id, m_session.meta.instanceLock.clientId());
}

QPair<QString, QString> AgentController::incidentTransaction() const {
    if (m_execution == nullptr) return {};
    const QString ws =
        AgentRepairState::transactionWorkspace(m_execution->repairState(), m_transactions,
                                              lockedClientId());
    if (ws.isEmpty()) return {};
    return {m_execution->repairState().transactionId, ws};
}

QString AgentController::stateBlockForCompaction(int maxTokens) const {
    AgentSessionStateBlock::Input input;
    const AgentInstanceLock &lock = m_session.meta.instanceLock;
    input.instanceId = lock.id;
    input.instanceName = lock.name;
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
        input.evidenceIds = m_execution->knownEvidenceIds();
        input.sealedCalls = m_execution->sealedSignatures();
    }
    return AgentSessionStateBlock::render(input, maxTokens);
}

void AgentController::startIncident(const char *reason, const QString &crashKey) {
    m_pendingNewCrashKey.clear();
    // 待附的 skill 与 HUD 标记只对「下一条消息」有效，是上一条会话留下的：换处置就作废，
    // 否则新会话的第一条消息会带上旧会话的 crash-rescue（#317 E3 修）。
    m_pendingAttachSkills.clear();
    m_pendingHudMessage = false;
    // 新处置只清空旧事务绑定，不关闭 Auto-safe：授权常驻状态由全局权限档决定。
    if (m_autoSafe.enabled()) {
        m_autoSafe.bindTransaction(QString(), QString());
    }
    m_workflow.reset();
    m_taskLedger->onWorkflowReset();
    if (m_execution != nullptr) m_execution->beginIncident();
    // 盘上也要有一份新的：没有它，读回来的是上一次处置的证据与事务引用。
    AgentRepairState::State state = AgentRepairState::fresh(
        m_session.meta.id, lockedClientId(), m_workflow.skill().id, QString::fromLatin1(reason));
    state.crashKey = crashKey;
    // 写入流水与认领记录是「这个会话动过盘上的什么」：换一次事故不撤销那些文件，照旧带着。
    if (m_execution != nullptr) {
        AgentRepairState::carryOverSessionWrites(&state, m_execution->repairState());
    }
    saveRepairState(state);
    loadRepairState();
    syncAutoSafeForPermissionMode();
    refreshExecutionUi();
}

void AgentController::resumeIncident() {
    m_pendingNewCrashKey.clear();
    // 同 `startIncident()`：上一条会话排下的待附 skill 与 HUD 标记不能带进这一条。
    m_pendingAttachSkills.clear();
    m_pendingHudMessage = false;
    // 切回已有会话：清内存账本，按当前权限档重绑 Auto-safe 到新会话/实例，不关闭它。
    const AgentSkill skill = usableSkill(m_session.meta.skill);
    m_workflow.setSkill(skill);
    // 只剩一种会话定义之后 `setSkill()` 遇到同 id 只换定义、不重置（#317 E3）。切会话时
    // 计划、阶段与碰过的工具必须归零：否则 A 会话的计划会覆盖 B 会话里同参数的调用，
    // A 调过的 `crashSnapshot` 也会让 B 的崩溃完成闸直接放行。按盘上状态续接由
    // `loadRepairState()` 负责（它会重新同步 crashKey）。
    m_workflow.reset();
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
    refreshComposerChips();
    if (m_page != nullptr) {
        m_page->showNotice(AgentExecutionController::crashNoticeText(true));
    }
}

void AgentController::applyNewIncidentFromTool() {
    // 只剩一种会话：`workflow.startNewIncident` 只重置处置，不切技能（#317 E3）。
    startIncident(AgentRepairState::Reason::kUserNewProblem);
    applySkillToLoop();
    flushSave(false);
    refreshComposerChips();
    if (m_page != nullptr) {
        m_page->showNotice(QCoreApplication::translate(
            "AgentController", "已按新问题处理；之前的对话保留。"));
    }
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
