/**
 * @file AgentControllerSend.cpp
 * @brief `AgentController` 的发送、HUD 发送、停止与重试（见 .hpp）。
 *
 * 发送前先脱敏、补齐空会话与续接提示；发送后把用户消息、标题与工具调用记进会话与日志。
 */

#include "AgentController.hpp"

#include "AgentPage.hpp"

#include "AgentControllerInternals.hpp"

#include "agent/AgentContextBuilder.hpp"
#include "agent/AgentRedaction.hpp"
#include "agent/AgentSessionLog.hpp"
#include "agent/AgentSkill.hpp"

#include "AgentComposer.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonDocument>
#include <QTimer>
#include <QUuid>

#include <utility>

using namespace AgentControllerInternals;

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
    // 去模式之后 HUD 不再切技能：同一套工具、同一份系统提示。常驻提示词不可用时照旧报错。
    if (!m_workflow.skill().promptAvailable()) {
        logPromptProblem(m_workflow.skill());
        const QString notice = QCoreApplication::translate(
            "AgentController", "智能体的提示词不可用，请重启启动器后再试。");
        if (m_page != nullptr) m_page->showNotice(notice);
        if (isHudSession()) emit hudFailed(notice);  // 否则 HUD 停在「正在想」
        return;
    }
    // HUD 的每条消息都带 Surface 提示；play 手册只在没加载过时附一次（#317 E3）。
    m_pendingHudMessage = true;
    m_pendingAttachSkills.append(QStringLiteral("play"));
    refreshChipBar();
    onSend(trimmed);
}

void AgentController::onSend(const QString &text) {
    if (m_loop->busy()) return;
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return;
    // 这两个标记只对**这一条**消息有效：HUD 的 Surface 行与待附带的 skill（#317 E3）。
    const bool fromHud = std::exchange(m_pendingHudMessage, false);
    QStringList attachSkills = std::exchange(m_pendingAttachSkills, QStringList{});

    refreshApiState();
    const QString problem = configurationProblem();
    if (!problem.isEmpty()) {
        if (m_page != nullptr) m_page->showNotice(problem);
        if (isHudSession()) emit hudFailed(problem);
        openSettings();
        return;
    }
    if (!m_workflow.skill().promptAvailable()) {
        logPromptProblem(m_workflow.skill());
        const QString notice = QCoreApplication::translate(
            "AgentController", "当前模式的提示词不可用，请重启启动器后再试。");
        if (m_page != nullptr) m_page->showNotice(notice);
        if (isHudSession()) emit hudFailed(notice);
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
        // 新会话从一次新的处置开始，并按当前权限档同步 Auto-safe 认领新会话。
        startIncident(AgentRepairState::Reason::kNewSession);
        if (m_autoSafe.adoptSession(m_session.meta.id)) syncAutoSafeContext();
    }

    QString textForSend = trimmed;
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
    // 上一次处置还没收尾（重启过、或者用户隔了一会儿又说"继续"）：把已知状态带给模型，
    // 它就不必靠聊天记忆猜下一步，也不会把同一份证据重采一遍。这段只进 `modelContext`，
    // 用户气泡里看到的还是他自己写的那句话；发一次就清，之后的消息不再重复带（#221 第 4 项）。
    if (resumeHasProgress()) {
        const QPair<QString, QString> transaction = liveTransaction();
        AgentRepairState::attachResumeNotice(&user, m_pendingResume, transaction.first,
                                             transaction.second);
        m_pendingResume = AgentRepairState::State{};
    }
    // HUD 的固定提示：只进 `modelContext`，不动系统提示，对前缀缓存无影响（#317 A.2）。
    if (fromHud) {
        user.modelContext += QStringLiteral(
            "\nSurface: HUD (small window). Keep replies to at most two short sentences.");
    }
    // 旧会话：处置有 crashKey、但 crash-rescue 还没加载过（卡片转发前建的会话、或旧版本写下的
    // 会话）。附一次就记进 loadedSkills，之后不再重复（#317 E3）。
    const AgentRepairState::State repairState =
        m_execution != nullptr ? m_execution->repairState() : AgentRepairState::State{};
    if (!repairState.crashKey.isEmpty() &&
        !repairState.loadedSkills.contains(QStringLiteral("crash-rescue"))) {
        attachSkills << QStringLiteral("crash-rescue") << QStringLiteral("repair-plan");
    }
    if (m_execution != nullptr && !attachSkills.isEmpty()) {
        m_execution->attachSkillsToUserMessage(&user, attachSkills);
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
    // 加密会话的日志留不了原文：用户消息只写指纹（和工具参数同一个写法）。
    {
        const bool encrypted = m_session.meta.encrypted;
        AgentSessionLog::append(
            m_session.meta.id, QStringLiteral("send"),
            QStringLiteral("user chars=%1 skill=%2 autosafe=%3 %4=%5")
                .arg(content.size())
                .arg(m_workflow.skill().id,
                     m_autoSafe.enabled() ? QStringLiteral("on") : QStringLiteral("off"),
                     encrypted ? QStringLiteral("textHash") : QStringLiteral("text"),
                     AgentSessionLog::protectSensitiveText(content.simplified().left(120),
                                                           encrypted)));
    }
    flushSave(true);
    refreshSessions();

    applySkillToLoop();
    m_loop->setSessionToolCalls(m_session.meta.toolCalls);
    m_loop->setHistory(m_session.messages);
    m_loop->start();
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

void AgentController::notePlayOutcome(const QString &sessionId, const QString &text) {
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return;
    const QString target = sessionId.trimmed();
    if (target.isEmpty()) return;
    // 一条本地助手消息（#1）：装完就启动那一段没有模型参与，但下一轮它要读得到发生了什么
    // ——所以落盘、随 `m_session.messages` 一起进历史。
    Agent::Message note;
    note.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    note.role = Agent::Role::Assistant;
    note.status = Agent::MessageStatus::Complete;
    note.createdAt = QDateTime::currentDateTimeUtc();
    note.content = trimmed;
    if (target != m_session.meta.id) {
        // 装的时候在另一条会话里（用户中途换了对话）：只改盘上那一份，屏上这一段不动。
        // NOTE: `keepUpdatedAt` 留着 —— 十分钟前那条会话不该因为一句结果重排到列表最上面。
        AgentSession session;
        QString problem;
        if (!m_store.load(target, &session, &problem)) return;
        session.messages.append(note);
        m_store.save(session, true, &problem, /*keepUpdatedAt=*/true);
        refreshSessions();
        return;
    }
    upsertAssistant(note);
    flushSave(true);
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
