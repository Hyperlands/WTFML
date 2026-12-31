/**
 * @file AgentControllerSessions.cpp
 * @brief `AgentController` 的会话载入、切换、保存与导出（见 .hpp）。
 *
 * 会话列表、当前会话、自动保存与工具卡历史都从这一份走；实例与崩溃、发送分别在其他文件。
 */

#include "AgentController.hpp"

#include "AgentComposer.hpp"
#include "AgentPage.hpp"

#include "AgentControllerInternals.hpp"
#include "AgentWebCard.hpp"

#include "agent/AgentSessionLog.hpp"
#include "agent/AgentToolDetailText.hpp"

#include "AgentViewTypes.hpp"
#include "InlineMessage.hpp"
#include "OverlayHost.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>

using namespace AgentControllerInternals;

namespace {

AgentView::SessionMeta viewMeta(const AgentSessionMeta &meta) {
    AgentView::SessionMeta view;
    view.id = meta.id;
    view.title = meta.title;
    view.updatedAt = meta.updatedAt;
    view.pinned = meta.pinned;
    view.encrypted = meta.encrypted;
    view.corrupt = meta.corrupt;
    view.unfinished = meta.unfinished;
    return view;
}

QList<AgentView::SessionMeta> viewMetas(const QList<AgentSessionMeta> &metas) {
    QList<AgentView::SessionMeta> views;
    views.reserve(metas.size());
    for (const AgentSessionMeta &meta : metas) {
        // 空「新对话」在第一条消息之前只是编辑器里的空白页，不进历史列表：
        // 否则它会带着创建时的时间戳（甚至几天前）占一行，看起来像一条旧会话。
        // 改过名 / 固定 / 加密 / 关联实例的空会话仍是用户主动留下的，照常显示。
        if (meta.messageCount == 0 && !meta.pinned && !meta.encrypted &&
            !meta.instanceLock.isValid() && AgentSessionTitle::isDefault(meta.title)) {
            continue;
        }
        views.append(viewMeta(meta));
    }
    return views;
}

}  // namespace

/// 这条会话上一次处置还没收尾（#10）：状态文件里记着事务 id，事务记录还在办，工作区登记着。
/// 事务不在这里存副本：id 对不上、记录不在、已经结束，一律当没有。
bool hasUnfinishedTransaction(AgentRepairState::Store &states,
                             const AgentRepairTransactionStore &transactions,
                             const QString &sessionId) {
    AgentRepairState::State state;
    if (!states.load(sessionId, &state, nullptr)) return false;
    if (!AgentRepairTransactionStore::validId(state.transactionId)) return false;
    AgentRepairTransactionRecord record;
    if (!transactions.load(state.transactionId, &record) || !record.active()) return false;
    if (record.workspaceId.isEmpty()) return false;
    if (!record.sessionId.isEmpty() && record.sessionId != sessionId) return false;
    return true;
}

void AgentController::loadInitialSession() {
    QStringList problems;
    m_store.finalizePendingDeletions(&problems);
    m_store.pruneOrphanedSessionData(&problems);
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
    // 启动后落在空白新对话（#10）：会话文件留到玩家真发第一句话时才建（`ensureBlankSession()`），
    // 旧会话都在左侧列表里。只有最近那条还有没收尾的修复事务时才打开它 —— 玩家得找得到正在修的东西。
    // 列表把置顶会话排在最前，`constFirst()` 不一定是最近更新的那条：按 `updatedAt` 现算。
    QString latest;
    QDateTime latestAt;
    for (const AgentSessionMeta &meta : metas) {
        if (!hasUnfinishedTransaction(m_repairState, m_transactions, meta.id)) continue;
        if (latest.isEmpty() || meta.updatedAt > latestAt) {
            latest = meta.id;
            latestAt = meta.updatedAt;
        }
    }
    if (!latest.isEmpty()) {
        selectSession(latest);
        return;
    }
    m_session = {};
    m_savePending = false;
    m_saveTimer->stop();
    // `setCurrentSession(QString())` 自己清消息区，标题写回「新对话」。
    if (m_page != nullptr) m_page->setCurrentSession(QString());
}

/// 从一条没动过的空「新对话」切走时把它丢掉：「+」复用空会话只管「别再建」，这里管「别攒下」
/// （r104：重启后列表里留了两条空「新对话」）。改过名 / 固定 / 加密 / 关联了实例的都算动过，留着。
/// 认标题一律用 `AgentSessionTitle::isDefault`：这里原来写的是 `QLatin1String("新对话")`，
/// UTF-8 字节被当成 Latin-1，跟盘上读回的标题永远不相等，条件一次都没成立过（r109）。
void AgentController::discardBlankCurrent(const QString &nextId) {
    const AgentSessionMeta &meta = m_session.meta;
    if (meta.id.isEmpty() || meta.id == nextId || !m_session.messages.isEmpty() ||
        !m_session.autoExecuted.isEmpty()) {
        return;
    }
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
    openSession(sessionId, /*resetHud=*/true);
}

void AgentController::openSession(const QString &sessionId, bool resetHud) {
    if (sessionId.isEmpty()) return;
    // #498：换会话先把挂起的图片实测收掉，否则它回来时会把这边的消息与附件发进新会话。
    cancelImageProbe();
    // 上一会话还没排上去的那段正文先刷进它自己，再切换。
    flushAssistantUpdate();
    // #389：缩略图与 data URL 按会话缓存，换会话就清。
    m_attachments.clearCaches();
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
    // 打开一条空「新对话」就算一次新的新对话：列表时间按打开这一刻算，不沿用旧文件里的时间。
    if (m_session.messages.isEmpty() && !m_session.meta.pinned && !m_session.meta.encrypted &&
        !m_session.meta.instanceLock.isValid() && AgentSessionTitle::isDefault(m_session.meta.title)) {
        m_session.meta.updatedAt = QDateTime::currentDateTimeUtc();
        m_store.save(m_session, false, nullptr);
    }
    if (!m_session.pendingApproval.isEmpty()) {
        // 重启/切回后旧审批不能自动执行，只能作废并重新请求。
        // 只是看一眼旧会话：作废过期审批不该把它顶到列表最上面（`keepUpdatedAt`）。
        m_session.pendingApproval = {};
        m_store.save(m_session, false, nullptr, /*keepUpdatedAt=*/true);
        if (m_page != nullptr) {
            m_page->showNotice(QCoreApplication::translate("AgentController", "上次未完成的审批已作废；需要重新请求并确认。"));
        }
    }
    m_savePending = false;
    m_saveTimer->stop();
    if (resetHud) emit hudConversationReset();
    updateHeader();
    // 会话里记着它上一轮挂在哪个处置上；换会话时工作流从头开始，旧计划不留。
    resumeIncident();
    // 会话日志文件名 = 会话 id，和 sessions/<id>.json 一一对应。
    AgentSessionLog::begin(m_session.meta.id, m_workflow.skill().id, m_profile.model);
    // 标题取自第一条用户消息，加密会话里它同样是原文，只写指纹。
    {
        const bool encrypted = m_session.meta.encrypted;
        AgentSessionLog::append(
            m_session.meta.id, QStringLiteral("session"),
            QStringLiteral("open %1=%2 messages=%3 toolCalls=%4 instance=%5")
                .arg(encrypted ? QStringLiteral("titleHash") : QStringLiteral("title"),
                     AgentSessionLog::protectSensitiveText(m_session.meta.title.left(60),
                                                           encrypted))
                .arg(m_session.messages.size())
                .arg(m_session.meta.toolCalls)
                .arg(m_session.meta.instanceLock.id));
    }
    m_lastContextPercent = 0;
    updateLongConversationHint();
    refreshComposerChips();
}

void AgentController::updateHeader() {
    if (m_page == nullptr) return;
    m_page->setCurrentSession(m_session.meta.id);
    m_page->setTitle(m_session.meta.title);
    m_page->setMessages(viewMessagesOf(m_session.messages));
    m_page->setToolCards(toolCardsFromHistory());
    m_page->setAutoExecutedCards(autoExecutedCardsFromSession());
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
        if (existing.id != message.id) continue;
        // 流式旧稿不许盖掉已经落盘的终稿：终稿带着 tool_calls 与最终状态，旧稿只会把它退回
        // 「正在生成…」，工具结果也跟着配不上（#289）。
        if (message.status == Agent::MessageStatus::Streaming &&
            existing.status != Agent::MessageStatus::Streaming) {
            return;
        }
        existing = message;
        replaced = true;
        break;
    }
    if (!replaced) {
        m_session.messages.append(message);
    }
    upsertPageMessage(viewMessageOf(message));
    scheduleSave();
}

void AgentController::scheduleAssistantFlush() {
    if (m_streamTimer == nullptr) return;
    if (!m_streamTimer->isActive()) m_streamTimer->start();
}

void AgentController::flushAssistantUpdate() {
    if (m_streamTimer != nullptr) m_streamTimer->stop();
    if (!m_streamPendingValid) return;
    m_streamPendingValid = false;
    const Agent::Message message = m_streamPending;
    m_streamPending = {};
    // 消息 id 不变、只是内容长了：去原位置换一份。
    upsertAssistant(message);
}

void AgentController::upsertPageMessage(const AgentView::Message &message) {
    if (m_page != nullptr) {
        // 还在流式的那一条走批量：一段正文只排一次字（#240）。收尾那一份即时落，
        // 保证调用方随后读到的界面状态就是最新的。
        if (message.status == AgentView::MessageStatus::Streaming) {
            m_page->upsertMessageBatched(message);
        } else {
            m_page->upsertMessage(message);
        }
    }
    emit hudMessage(message);
}

void AgentController::upsertPageToolCard(const AgentView::ToolCard &card) {
    if (m_page != nullptr) m_page->upsertToolCard(card);
    // HUD 不画工具卡，只留一行状态（方案 §4.2）：进行中写「<显示名>…」，结束就收起这一行。
    const bool running = card.status == AgentView::ToolCardStatus::Running;
    // 联网那张卡的标题本身就是「正在搜索「…」」，原样给出去。
    const bool web = card.id.startsWith(QLatin1String("web:"));
    emit hudToolStatus(!running ? QString() : web ? card.title : card.title + QStringLiteral("…"),
                       running && card.mutating, running && web);
}

bool AgentController::refreshWebCard(const QString &callId, const QString &toolName) {
    if (!AgentWebCard::isWebTool(toolName)) return false;
    const AgentView::ToolCard card =
        AgentWebCard::build(m_session.messages, callId, m_loop->busy(),
                            m_loop->state() == AgentLoop::State::AwaitingApproval);
    if (card.id.isEmpty()) return false;
    upsertPageToolCard(card);
    return true;
}

void AgentController::showPageApproval(const QJsonObject &request) {
    if (m_page != nullptr) m_page->showApproval(request);
    emit hudApproval(request);
}

void AgentController::hidePageApproval() {
    if (m_page != nullptr) m_page->hideApproval();
    emit hudApprovalHidden();
}

void AgentController::setPageStreaming(bool streaming) {
    if (m_page != nullptr) m_page->setStreaming(streaming);
    emit hudStreaming(streaming);
}

bool AgentController::isCurrentSessionUsable() {
    if (m_session.meta.id.isEmpty()) return false;
    if (m_session.meta.corrupt || m_session.meta.archived ||
        m_session.meta.deletionState != QLatin1String("none")) {
        return false;
    }
    if (m_session.meta.encrypted) {
        AgentSession probe;
        if (!m_store.load(m_session.meta.id, &probe, nullptr)) return false;
    }
    return true;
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

bool AgentController::ensureBlankSession(bool resetHud) {
    if (m_loop->busy()) {
        m_loop->cancel();
        flushSave(true);
    }
    // 空会话复用：当前这条还没内容且可用就继续用它；否则盘上已有现成的空「新对话」就切过去，
    // 不再多建一条同名空会话。
    if (m_session.meta.id.isEmpty() || !m_session.messages.isEmpty() ||
        !m_session.autoExecuted.isEmpty() || m_session.meta.instanceLock.isValid() ||
        m_session.meta.corrupt || m_session.meta.archived ||
        m_session.meta.deletionState != QLatin1String("none")) {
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
            openSession(reuseId, resetHud);
            if (m_session.meta.id == reuseId) return true;
        }
        AgentSession created;
        QString problem;
        if (!m_store.create(&created, &problem)) {
            if (m_page != nullptr) m_page->showNotice(problem);
            return false;
        }
        m_session = created;
        // 新会话没有状态文件，内存里也必须是干净的（#221 第 4 项）；旧计划与 Auto-safe
        // 一并作废（#209 B2-4 P1）。
        startIncident(AgentRepairState::Reason::kNewSession);
    }
    // 空「新对话」可能从盘上复用了很早以前的一条；它现在就是当前新会话，列表里的
    // 相对时间应从现在算，而不是保留旧 updatedAt（否则会显示「14 分钟前」而内容为空）。
    if (!m_session.meta.id.isEmpty()) {
        m_session.meta.updatedAt = QDateTime::currentDateTimeUtc();
        m_store.save(m_session, false, nullptr);
    }
    return true;
}

bool AgentController::onNewSession() {
    cancelImageProbe();
    if (!ensureBlankSession(/*resetHud=*/true)) return false;
    emit hudConversationReset();
    m_lastContextPercent = 0;
    updateLongConversationHint();
    refreshSessions();
    updateHeader();
    refreshApiState();
    return true;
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
        QCoreApplication::translate("AgentController",
                                    "将删除本会话的正文、恢复快照、附件、缓存、artifacts、"
                                    "关联事务、工作区和日志；文件维护备份会保留。确认删除？"),
        QStringList{QCoreApplication::translate("AgentController", "删除"), QCoreApplication::translate("AgentController", "取消")}, 1, 0);
    if (choice != 0) return;
    // #498：删的正是当前会话时，挂起的图片实测要一并收掉。
    if (m_session.meta.id == sessionId) cancelImageProbe();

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
        emit hudConversationReset();
    } else {
        selectSession(metas.constFirst().id);
    }
    refreshSessions();
    // 删掉的是当前会话时，Auto-safe 绑的是一条已经没有的会话：按当前权限档重新认领（#317 E3）。
    syncAutoSafeForPermissionMode();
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
        m_page->showNotice(encrypted ? QCoreApplication::translate("AgentController", "正文已加密，绑定当前 Windows 用户。历史附件、快照及日志可在「存储范围与迁移」中处理。")
                                     : QCoreApplication::translate("AgentController", "当前正文和新附件改为明文，历史附件、快照与日志保持原样。"));
    }
    refreshSessions();
}

void AgentController::onStorageHistoryRequested() {
    if (m_overlay == nullptr || m_session.meta.id.isEmpty()) return;
    const QString id = m_session.meta.id;
    const QString title = tr("存储范围与迁移");
    const QString scope = tr("正文随开关重写，标题和时间始终为明文。\n"
                             "新附件和新快照随开关存储。旧附件和旧快照需单独迁移。\n"
                             "日志文件不加密。开启后新消息只记摘要，旧日志仍可能含消息片段。");
    if (!m_session.meta.encrypted) {
        InlineMessage::information(m_overlay, title, scope + tr("\n先开启加密存储，即可迁移此会话的历史数据。"));
        return;
    }
    if (m_loop->busy()) {
        InlineMessage::information(m_overlay, title, scope + tr("\n请等当前回复结束后再迁移。"));
        return;
    }
    bool clearLogs = false;
    const int choice = InlineMessage::ask(
        m_overlay, MessageKind::Question, title, scope,
        {tr("迁移历史数据"), tr("取消")}, 1, -1, false,
        tr("迁移会用当前 Windows 用户加密此会话的旧附件和恢复快照。保留原有恢复点。"),
        tr("迁移成功后删除该会话的新旧日志，无法撤销"), &clearLogs);
    if (choice != 0 || m_session.meta.id != id || !m_session.meta.encrypted || m_loop->busy()) return;
    QString problem;
    if (!m_store.encryptHistory(id, clearLogs, &problem)) {
        InlineMessage::warning(m_overlay, title, problem);
        return;
    }
    if (m_page != nullptr)
        m_page->showNotice(clearLogs ? tr("历史附件和快照已加密，旧日志已清除。")
                                     : tr("历史附件和快照已加密，旧日志已保留。"));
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
        emit hudConversationReset();
    } else {
        selectSession(metas.constFirst().id);
    }
    refreshSessions();
    // 删掉当前会话之后没有可绑的会话：Auto-safe 按当前权限档重新认领（#317 E3）。
    syncAutoSafeForPermissionMode();
    return true;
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

QList<AgentView::ToolCard> AgentController::toolCardsFromHistory() const {
    QList<AgentView::ToolCard> cards;
    QString lastVisibleMessageId;
    bool webShown = false;  // 这一轮的联网卡已经摆过了
    for (const Agent::Message &message : m_session.messages) {
        if (message.role == Agent::Role::User) webShown = false;
        if (message.role != Agent::Role::Tool) {
            lastVisibleMessageId = message.id;
            continue;
        }
        if (AgentWebCard::isWebTool(message.toolName)) {
            if (webShown) continue;
            const AgentView::ToolCard web =
                AgentWebCard::build(m_session.messages, message.toolCallId, m_loop->busy(),
                                    m_loop->state() == AgentLoop::State::AwaitingApproval);
            if (!web.id.isEmpty()) {
                webShown = true;
                cards.append(web);
                continue;
            }
        }
        AgentView::ToolCard card;
        card.id = message.toolCallId.isEmpty() ? message.id : message.toolCallId;
        card.afterMessageId = lastVisibleMessageId;
        card.title = toolCardTitle(message.toolName);
        QJsonObject body = QJsonDocument::fromJson(message.content.toUtf8()).object();
        const QJsonObject data = body.value(QStringLiteral("data")).toObject();
        const Agent::ErrorKind kind = Agent::errorFromKey(
            body.value(QStringLiteral("error")).toObject().value(QStringLiteral("kind")).toString());
        const AgentToolDetailText::CardText text = AgentToolDetailText::cardText(
            message.toolName, body.value(QStringLiteral("ok")).toBool(false), kind,
            body.value(QStringLiteral("summary")).toString(), data);
        card.summary = text.summary;
        card.detail = text.detail;
        card.rawDetail = QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Indented));
        card.status = toolCardStatus(text.outcome);
        card.mutating = toolIsMutating(message.toolName);
        cards.append(card);
    }
    return cards;
}

void AgentController::showToolCardsFromHistory() {
    if (m_page != nullptr) m_page->setToolCards(toolCardsFromHistory());
}
