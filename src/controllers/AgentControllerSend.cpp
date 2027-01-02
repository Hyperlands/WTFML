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
#include "agent/AgentGameAsk.hpp"
#include "agent/AgentRedaction.hpp"
#include "agent/AgentSessionLog.hpp"
#include "agent/AgentSettings.hpp"
#include "agent/AgentSkill.hpp"

#include "AgentComposer.hpp"
#include "AgentProviderCatalog.hpp"
#include "AgentViewTypes.hpp"
#include "InlineMessage.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonDocument>
#include <QTimer>
#include <QUuid>

#include <utility>

using namespace AgentControllerInternals;

void AgentController::sendFromHud(const QString &text) {
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty() || m_loop->busy()) return;
    // #317 E6：HUD 跟随智能体页当前会话。无会话时新建一条；当前会话不可用（加密未解锁、
    // 已归档、损坏等）时另建空会话并切过去，在 HUD 出一行「已新建会话。」。
    if (m_session.meta.id.isEmpty()) {
        if (!ensureBlankSession(/*resetHud=*/false)) return;
        updateHeader();
        refreshSessions();
    } else if (!isCurrentSessionUsable()) {
        m_session = {};
        if (!ensureBlankSession(/*resetHud=*/false)) return;
        updateHeader();
        refreshSessions();
        emit hudNotice(QCoreApplication::translate("AgentController", "已新建会话。"));
    }
    // 去模式之后 HUD 不再切技能：同一套工具、同一份系统提示。常驻提示词不可用时照旧报错。
    if (!m_workflow.skill().promptAvailable()) {
        logPromptProblem(m_workflow.skill());
        const QString notice = QCoreApplication::translate(
            "AgentController", "智能体提示词不可用，请重启启动器后再试。");
        if (m_page != nullptr) m_page->showNotice(notice);
        emit hudFailed(notice);  // 否则 HUD 停在「正在想」
        return;
    }
    // HUD 的每条消息都带 Surface 提示；play 手册只在没加载过时附一次（#317 E3）。
    m_pendingHudMessage = true;
    m_pendingAttachSkills.append(QStringLiteral("play"));
    refreshComposerChips();
    onSend(trimmed, {});
}

QString AgentController::sendFromGame(const QString &gameSessionKey, const QString &instanceId,
                                      const QString &text, const QJsonObject &context) {
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return {};
    // 先查能不能发：不能发就回一句原因（由调用方发回游戏聊天栏），不建会话、不发消息、
    // 不打开设置页 —— 玩家在游戏里要看到原因，而不是悄无声息地没有反应。
    if (m_loop->busy()) {
        return QCoreApplication::translate("AgentController", "智能体正忙，请稍候再试。");
    }
    if (m_imageProbePending) {
        return QCoreApplication::translate("AgentController",
                                           "正在确认当前模型是否支持图片输入，请稍候再试。");
    }
    const QString problem = configurationProblem();
    if (!problem.isEmpty()) return problem;
    if (!m_workflow.skill().promptAvailable()) {
        logPromptProblem(m_workflow.skill());
        return QCoreApplication::translate("AgentController",
                                           "智能体提示词不可用，请重启启动器后再试。");
    }
    // 一次游戏一条对话：这次游戏已经有一条就接着用；玩家中途在启动器里切去了别的对话，
    // 切回那条再发；那条已不可用（归档、损坏、加密未解锁）就另起一条。
    const QString mapped = m_gameSessions.value(gameSessionKey);
    bool usable = false;
    if (!mapped.isEmpty()) {
        AgentSession probe;
        usable = m_store.load(mapped, &probe, nullptr) && !probe.meta.corrupt &&
                 !probe.meta.archived && probe.meta.deletionState == QLatin1String("none");
        if (usable && mapped != m_session.meta.id) selectSession(mapped);
        usable = usable && m_session.meta.id == mapped;
    }
    if (!usable) {
        if (!ensureBlankSession(/*resetHud=*/false)) {
            return QCoreApplication::translate("AgentController", "无法新建会话，请稍后再试。");
        }
        updateHeader();
        refreshSessions();
        // 这里不再发「已新建会话。」：游戏里那一问的对话框底部会一直挂着它，和答案无关。
        m_gameSessions.insert(gameSessionKey, m_session.meta.id);
        // 会话账上那一栏跟着换：重开启动器之后这一局接着用同一条对话。
        emit gameSessionMapped(gameSessionKey, m_session.meta.id);
    }
    // 锁到这一次游戏的实例（与文件缺失转发同一个写法）。
    lockInstanceForHandoff(findInstance(instanceId, false));
    // 游戏内只答不改：`in-game` 手册只在没加载过时附一次（去重由 loadedSkills 管）。
    // 现场只进 `modelContext`：用户气泡里还是玩家问的那句话。
    m_pendingGameContext = AgentGameAsk::contextLine(context);
    m_pendingGameTurn = true;
    m_pendingAttachSkills.append(QStringLiteral("in-game"));
    refreshComposerChips();
    emit gameTurnStarting(gameSessionKey);
    onSend(trimmed, {});
    return {};
}

void AgentController::forgetGameSession(const QString &gameSessionKey) { m_gameSessions.remove(gameSessionKey); }

void AgentController::rememberGameSession(const QString &gameSessionKey, const QString &conversationId) {
    if (gameSessionKey.isEmpty() || conversationId.isEmpty()) return;
    // 这个 id 就是从会话账上读出来的（`MainWindow::restoreGameAsk()` 递进来的），装回去就完事：
    // **不发 `gameSessionMapped`** —— 那会让主窗口把它原样再写一遍盘。
    m_gameSessions.insert(gameSessionKey, conversationId);
}

void AgentController::onSend(const QString &text,
                             const QList<AgentView::PendingAttachment> &attachments) {
    if (m_loop->busy() || m_imageProbePending) return;
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty() && attachments.isEmpty()) return;
    // 这四个标记只对**这一条**消息有效：HUD 的 Surface 行、待附带的 skill（#317 E3）、
    // 游戏内提问的现场（#204）与「这一回合是游戏内提问」。
    const bool fromHud = std::exchange(m_pendingHudMessage, false);
    const bool fromGame = std::exchange(m_pendingGameTurn, false);
    QStringList attachSkills = std::exchange(m_pendingAttachSkills, QStringList{});
    const QString gameContext = std::exchange(m_pendingGameContext, QString());

    refreshApiState();
    const QString problem = configurationProblem();
    if (!problem.isEmpty()) {
        if (m_page != nullptr) m_page->showNotice(problem);
        emit hudFailed(problem);
        openSettings();
        return;
    }
    if (!m_workflow.skill().promptAvailable()) {
        logPromptProblem(m_workflow.skill());
        const QString notice = QCoreApplication::translate(
            "AgentController", "智能体提示词不可用，请重启启动器后再试。");
        if (m_page != nullptr) m_page->showNotice(notice);
        emit hudFailed(notice);
        return;
    }

    // #389：先编码再预检 —— 弹窗里列的数字就是真要发出去的数字。预检在建会话之前。
    const QList<EncodedAttachment> encoded = encodePending(attachments);
    // 图片输入是「自动」且这个模型还没结论：先向接口实测一次收不收图片，实测回来再预检、再发。
    // 内置目录里的标记不作数（deepseek-flash 被旧标记拦过），也不拿一次 400 换答案。
    if (needsImageProbe(encoded)) {
        m_imageProbePending = true;
        if (m_page != nullptr) {
            m_page->showNotice(QCoreApplication::translate("AgentController",
                                                          "正在确认当前模型是否支持图片输入…"));
        }
        // #498：发起时的会话记下来；实测回来时已经换过会话就作废，不能把旧会话的消息与附件
        // 发进新打开的那一条。
        const QString probeSessionId = m_session.meta.id;
        requestImageProbe(
            m_profile.baseUrl, m_profile.model, m_profile.authMode, currentApiKey(),
            qMin(m_profile.timeoutSec, 30),
            [this, trimmed, encoded, fromHud, fromGame, attachSkills, gameContext, probeSessionId](
                bool ok, bool supported, const QString &summary) {
                Q_UNUSED(supported);  // 结论已经记进缓存，预检那边按缓存判
                m_imageProbePending = false;
                if (!probeSessionId.isEmpty() && probeSessionId != m_session.meta.id) return;
                if (!ok) {
                    showImageProbeBlocked(summary);
                    return;
                }
                proceedSend(trimmed, encoded, fromHud, fromGame, attachSkills, gameContext);
            });
        return;
    }
    proceedSend(trimmed, encoded, fromHud, fromGame, attachSkills, gameContext);
}

bool AgentController::needsImageProbe(const QList<EncodedAttachment> &encoded) const {
    const QString mode = m_profile.imageInput.trimmed().toLower();
    if (!mode.isEmpty() && mode != QLatin1String("auto")) return false;
    bool hasImage = false;
    for (const EncodedAttachment &item : encoded) {
        if (item.mimeType != QLatin1String("text/plain")) {
            hasImage = true;
            break;
        }
    }
    if (!hasImage) return false;
    return !knownImageSupport(m_profile.baseUrl, m_profile.model, m_profile.authMode).has_value();
}

void AgentController::showImageProbeBlocked(const QString &reason) const {
    const QString text =
        QCoreApplication::translate("AgentController",
                                    "未能确认当前模型是否支持图片输入，附件已保留在输入框。\n原因：%1\n"
                                    "可稍后重试，或在「API 与模型设置」中将「图片输入」改为「支持」。")
            .arg(reason);
    const QString title = QCoreApplication::translate("AgentController", "附件不能发送");
    if (m_overlay != nullptr) {
        InlineMessage::warning(m_overlay, title, text);
    } else if (m_page != nullptr) {
        m_page->showNotice(text);
    }
}

void AgentController::proceedSend(const QString &trimmed, const QList<EncodedAttachment> &encoded,
                                  bool fromHud, bool fromGame, const QStringList &attachSkills,
                                  const QString &gameContext) {
    if (m_loop->busy()) return;
    if (!encoded.isEmpty()) {
        AgentAttachmentPolicy::Request request;
        request.imageInput = m_profile.imageInput;
        request.liveSupportsImages =
            knownImageSupport(m_profile.baseUrl, m_profile.model, m_profile.authMode);
        request.cloudDeployment = m_profile.deployment != QLatin1String("local") &&
                                  !AgentProviderCatalog::isLocalBaseUrl(m_profile.baseUrl);
        request.imageEgressAcknowledged = m_profile.imageEgressAcknowledged;
        request.strictEgress = AgentSettings::strictEgress();
        request.items = encoded;
        request.sessionBytes = m_attachments.sessionBytes(m_session.meta.id);
        request.sessionQuota = m_attachments.sessionQuotaBytes();
        const AgentAttachmentPolicy::Result result = AgentAttachmentPolicy::evaluate(request);
        if (result.hasBlock()) {
            showAttachmentsBlocked(result, int(encoded.size()));
            return;
        }
        if (result.needsConfirm() && !confirmImageEgress(result, encoded)) return;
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
    QList<Agent::Attachment> storedAttachments;
    removeTrailingFailedAssistant();
    const AgentRedaction::Result redacted = AgentRedaction::redact(textForSend);
    if (redacted.containsCredentials()) {
        if (m_page != nullptr) {
            m_page->showNotice(QCoreApplication::translate("AgentController", "检测到疑似凭据（%1），已在本机遮挡后再发送。")
                                   .arg(redacted.kinds.join(QCoreApplication::translate("AgentController", "、"))));
        }
    }
    const QString content = redacted.text;
    // #389：只带附件发送是合法的 —— 正文与附件都空才取消。
    if (content.trimmed().isEmpty() && encoded.isEmpty()) {
        if (m_page != nullptr) m_page->showNotice(QCoreApplication::translate("AgentController", "消息只包含凭据，已取消发送。"));
        return;
    }

    // #389：附件落盘（配额复核、加密）。落不成就不发请求、输入框与待发附件一个都不清。
    int imageCount = 0;
    int fileCount = 0;
    for (const EncodedAttachment &item : encoded) {
        Agent::Attachment attachment;
        QString putProblem;
        if (!m_attachments.put(m_session.meta.id, m_session.meta.encrypted, item, &attachment,
                               &putProblem)) {
            if (m_page != nullptr) m_page->showNotice(putProblem);
            return;
        }
        if (attachment.isText()) {
            ++fileCount;
        } else {
            ++imageCount;
        }
        storedAttachments.append(attachment);
    }

    Agent::Message user;
    user.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    user.role = Agent::Role::User;
    user.content = content;
    user.attachments = storedAttachments;
    user.modelContext = AgentContextBuilder::runtimeContextLine();
    if (m_workflow.active()) {
        user.modelContext += QStringLiteral("\nWorkflow state at the start of this turn (launcher metadata): %1")
                                .arg(QString::fromUtf8(QJsonDocument(m_workflow.statusJson())
                                                           .toJson(QJsonDocument::Compact)));
    }
    // 服务端会话没有客户端实例：需要实例的工具这次不下发，把这件事告诉模型，
    // 免得它先去撞 `instance.context` 拿一句「会话尚未锁定实例」再换路。
    const AgentToolAvailability availability = toolAvailability();
    const QStringList unavailable = AgentToolRegistry::unavailableGroups(availability);
    if (!unavailable.isEmpty()) {
        if (availability.inGameTurn) {
            user.modelContext += QStringLiteral(
                "\nTools not available in this turn (in-game question, answer only): %1. "
                "Do not install, remove or change anything; say the change has to wait until the "
                "player quits the game.")
                .arg(unavailable.join(QStringLiteral(", ")));
        } else if (availability.serverSession) {
            user.modelContext += QStringLiteral(
                "\nTools not available in this session (server session, no client instance): %1. "
                "Server evidence: logs.tail, logs.search, logs.readRange, crash.list, "
                "crash.readFull, diagnostics.crashSnapshot, server.overview.")
                .arg(unavailable.join(QStringLiteral(", ")));
        } else {
            user.modelContext += QStringLiteral(
                "\nTools not available in this session (client instance, no server attached): %1.")
                .arg(unavailable.join(QStringLiteral(", ")));
        }
    }
    // 首轮带上锁定实例的概况（#499 第 4 项）：非崩溃提问的第一轮必跑一次 `instance.context`
    // 才能拿到 MC 版本与加载器。只在本会话的第一条用户消息上给一次，读不到实例事实就不给。
    // 严格模式只接受用户在实例菜单中预览并加入输入框的文字，包括从 HUD 发起的会话。
    if (m_session.messages.isEmpty() && !AgentSettings::strictEgress()) {
        const QString summary = lockedInstanceSummary();
        if (!summary.isEmpty()) {
            user.modelContext += QLatin1Char('\n') + summary;
        }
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
    // 孤儿事务（别的会话留下的、或工作区登记已失效的）：给一行，模型直接 repair.recover。
    const QString orphan = orphanTransactionNotice();
    if (!orphan.isEmpty() && !user.modelContext.contains(orphan)) {
        user.modelContext += QLatin1Char('\n') + orphan;
    }
    // HUD 的固定提示：只进 `modelContext`，不动系统提示，对前缀缓存无影响（#317 A.2）。
    if (fromHud) {
        user.modelContext += QStringLiteral(
            "\nSurface: HUD (small window). Keep replies to at most two short sentences.");
    }
    // 游戏内提问（#204）：游戏报来的现场（版本、加载器、维度、手持物品）也只进 `modelContext`。
    if (!gameContext.isEmpty()) {
        user.modelContext += QLatin1Char('\n') + gameContext;
    }
    // 旧会话：处置有 crashKey、但 crash-rescue 还没加载过（卡片转发前建的会话、或旧版本写下的
    // 会话）。附一次就记进 loadedSkills，之后不再重复（#317 E3）。
    QStringList skills = attachSkills;
    const AgentRepairState::State repairState =
        m_execution != nullptr ? m_execution->repairState() : AgentRepairState::State{};
    if (!m_session.meta.instanceLock.server && !repairState.crashKey.isEmpty() &&
        !repairState.loadedSkills.contains(QStringLiteral("crash-rescue"))) {
        skills << QStringLiteral("crash-rescue") << QStringLiteral("repair-plan");
    }
    if (m_execution != nullptr && !skills.isEmpty()) {
        m_execution->attachSkillsToUserMessage(&user, skills);
    }
    user.status = Agent::MessageStatus::Complete;
    user.createdAt = QDateTime::currentDateTimeUtc();
    m_session.messages.append(user);
    if (m_session.meta.title.isEmpty() || m_session.meta.title == QCoreApplication::translate("AgentController", "新对话")) {
        // 只带附件发送时标题取第一个附件名，否则永远停在「新对话」。
        m_session.meta.title = AgentSessionTitle::fromMessage(
            content.trimmed().isEmpty() && !storedAttachments.isEmpty()
                ? storedAttachments.constFirst().fileName
                : content);
    }
    m_session.meta.provider = QJsonObject{{QStringLiteral("profileId"), m_profile.id},
                                          {QStringLiteral("model"), m_profile.model},
                                          {QStringLiteral("deployment"), m_profile.deployment}};
    if (m_page != nullptr) {
        upsertPageMessage(viewMessageOf(user));
        m_page->setTitle(m_session.meta.title);
        m_page->composer()->clear();
        m_page->clearPendingAttachments();
        m_page->showNotice(QString());
    }
    // 加密会话的日志留不了原文：用户消息只写指纹（和工具参数同一个写法）。
    // #389：附件只记计数，不记文件名。
    {
        const bool encrypted = m_session.meta.encrypted;
        AgentSessionLog::append(
            m_session.meta.id, QStringLiteral("send"),
            QStringLiteral("user chars=%1 skill=%2 autosafe=%3 images=%4 files=%5 %6=%7")
                .arg(content.size())
                .arg(m_workflow.skill().id,
                     m_autoSafe.enabled() ? QStringLiteral("on") : QStringLiteral("off"))
                .arg(imageCount)
                .arg(fileCount)
                .arg(encrypted ? QStringLiteral("textHash") : QStringLiteral("text"),
                     AgentSessionLog::protectSensitiveText(content.simplified().left(120),
                                                           encrypted)));
    }
    flushSave(true);
    refreshSessions();

    applySkillToLoop();
    // 这一回合是不是游戏内提问：整轮工具表按它收窄（`toolAvailability()` 现算）。
    m_turnInGame = fromGame;
    m_loop->setSessionToolCalls(m_session.meta.toolCalls);
    m_loop->setHistory(m_session.messages);
    m_loop->start();
}

void AgentController::onStop() {
    // #498：实测没回来之前循环并不忙（看门狗最长 35 秒），停止键要收掉这次实测，
    // 否则附件会自己发出去。
    if (m_imageProbePending) {
        cancelImageProbe();
        const QString notice = QCoreApplication::translate(
            "AgentController", "已取消图片输入检测，附件仍保留在输入框。");
        if (m_page != nullptr) m_page->showNotice(notice);
        emit hudNotice(notice);
        return;
    }
    if (!m_loop->busy()) return;
    // 停在这一轮中间：游戏内提问那一回合到此为止，别把收窄的工具表留给下一轮。
    m_turnInGame = false;
    // #498：提交正在写回实例文件时拒绝停止（引擎那一侧也拒），强杀会留下半份事务。
    if (m_compositeEngine != nullptr && m_compositeEngine->committing()) {
        const QString notice = QCoreApplication::translate(
            "AgentController", "文件正在提交，无法安全停止；提交结束后会照常给出结果。");
        if (m_page != nullptr) m_page->showNotice(notice);
        emit hudNotice(notice);
        return;
    }
    m_loop->cancel();
    m_saveTimer->stop();
    flushSave(true);
    setPageStreaming(false);
    const QString notice = QCoreApplication::translate("AgentController", "已停止生成，已保留收到的部分。");
    if (m_page != nullptr) m_page->showNotice(notice);
    emit hudNotice(notice);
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
    m_turnInGame = false;
    applySkillToLoop();
    m_loop->setSessionToolCalls(m_session.meta.toolCalls);
    m_loop->setHistory(m_session.messages);
    m_loop->start();
}

void AgentController::onContinue(const QString &messageId) {
    if (m_loop->busy()) return;
    if (m_session.messages.isEmpty()) return;
    qsizetype assistantIndex = m_session.messages.size() - 1;
    while (assistantIndex >= 0 && m_session.messages.at(assistantIndex).role == Agent::Role::Tool) {
        --assistantIndex;
    }
    if (assistantIndex < 0) return;
    const Agent::Message last = m_session.messages.at(assistantIndex);
    // 只接「流中断、且已经收到一段正文」的那一条：没正文可接的只能重试。
    if (last.id != messageId || last.role != Agent::Role::Assistant ||
        last.status != Agent::MessageStatus::Interrupted || last.content.trimmed().isEmpty()) {
        return;
    }
    // 已收到的正文留在历史里当断点；已经跑完的工具调用连同结果一起留着，不重放。
    Agent::Message resume;
    resume.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    resume.role = Agent::Role::User;
    resume.status = Agent::MessageStatus::Complete;
    resume.createdAt = QDateTime::currentDateTimeUtc();
    resume.content = QCoreApplication::translate("AgentController", "继续");
    resume.modelContext = QStringLiteral(
        "Launcher note, not a user message: the previous reply was cut off mid-stream. The text "
        "already received is kept above as the prefix: continue from where it stopped, do not "
        "repeat it, and do not re-run tool calls that already have results.");  // i18n-ignore
    m_session.messages.append(resume);
    m_turnInGame = false;
    if (m_page != nullptr) upsertPageMessage(viewMessageOf(resume));
    AgentSessionLog::append(m_session.meta.id, QStringLiteral("send"),
                            QStringLiteral("continue after stream interruption"));
    flushSave(true);
    applySkillToLoop();
    m_loop->setSessionToolCalls(m_session.meta.toolCalls);
    m_loop->setHistory(m_session.messages);
    m_loop->start();
}

void AgentController::noteUnfinishedIncident() {
    // 轮次收尾时还开着事务 = 这次处置没收尾：状态落盘、下一条消息带恢复说明、会话列表标「未收尾」。
    const QPair<QString, QString> transaction = liveTransaction();
    const bool unfinished = !transaction.first.isEmpty();
    if (unfinished && m_execution != nullptr) {
        saveRepairState(m_execution->repairState());
        m_pendingResume = m_execution->repairState();
    }
    if (m_session.meta.unfinished == unfinished) return;
    m_session.meta.unfinished = unfinished;
    flushSave(true);
}
