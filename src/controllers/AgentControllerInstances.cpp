/**
 * @file AgentControllerInstances.cpp
 * @brief `AgentController` 的实例锁定、崩溃入口与修复状态（见 .hpp）。
 *
 * 实例来自会话锁定或主页当前实例；崩溃入口另起会话、锁住崩的那个实例并带摘要开工；
 * 修复状态只在当前会话内有效，换会话或换实例就作废。
 */

#include "AgentController.hpp"

#include "AgentPage.hpp"

#include "AgentControllerInternals.hpp"

#include "AgentComposer.hpp"

#include "agent/AgentContextBuilder.hpp"
#include "agent/AgentGameHost.hpp"
#include "agent/AgentGameToolEngine.hpp"
#include "agent/AgentLaunchHost.hpp"
#include "agent/AgentModHost.hpp"
#include "agent/AgentModToolEngine.hpp"
#include "agent/AgentPlayToolEngine.hpp"
#include "agent/AgentJfrToolEngine.hpp"
#include "agent/AgentPerfToolEngine.hpp"
#include "agent/AgentRepairHost.hpp"
#include "agent/AgentRepairToolEngine.hpp"
#include "agent/AgentTestLaunchToolEngine.hpp"

#include "agent/AgentInstanceLock.hpp"
#include "agent/AgentRepairState.hpp"
#include "agent/AgentSessionLog.hpp"
#include "agent/AgentWorkspaceStore.hpp"

#include "AgentViewTypes.hpp"
#include "InlineMessage.hpp"
#include "OverlayHost.hpp"

#include "util/AppPaths.hpp"
#include "manage/InstanceFiles.hpp"
#include "server/ServerRegistry.hpp"

#include <QCoreApplication>
#include <QFileInfo>
#include <QJsonObject>
#include <QUrl>
#include <algorithm>

using namespace AgentControllerInternals;

bool AgentController::askAboutCrash(const QString &context, const QString &instanceId,
                                    const QString &crashKey, const QString &serverRootId) {
    return forwardCrash(context, instanceId, crashKey, serverRootId, {});
}

bool AgentController::askAboutCrashInSession(const QString &sessionId, const QString &context,
                                             const QString &instanceId, const QString &crashKey) {
    return forwardCrash(context, instanceId, crashKey, {}, sessionId);
}

bool AgentController::forwardCrash(const QString &context, const QString &instanceId,
                                   const QString &crashKey, const QString &serverRootId,
                                   const QString &chosenSession) {
    const bool server = !serverRootId.isEmpty();
    const auto target = findInstance(instanceId, server);
    if (m_page == nullptr || m_page->composer() == nullptr) return false;
    // 新建和切换会话都可能取消当前回合，必须在两条路径之前检查。
    if (m_loop->busy() || m_imageProbePending) {
        m_page->showNotice(tr("当前对话正在执行，请等它结束或先停止后再试。"));
        return false;
    }
    refreshApiState();
    const QString problem = configurationProblem();
    if (!problem.isEmpty()) {
        m_page->showNotice(problem);
        openSettings();
        return false;
    }
    if (!target.isValid() || !target.exists || (server && target.gameRootId != serverRootId)) {
        m_page->showNotice(server ? tr("此服务端已不在当前游戏目录。")
                                  : tr("实例「%1」已不在当前游戏目录。").arg(instanceId));
        return false;
    }
    const auto sameTarget = [&](const AgentInstanceLock &lock) {
        return AgentInstanceLocks::isUsable(lock, target);
    };
    // 同一目标、同一次崩溃复用已有会话。
    if (chosenSession.isEmpty() && !crashKey.isEmpty()) {
        const auto matchesKey = [&](const QString &sessionId) {
            if (sessionId.isEmpty()) return false;
            if (sessionId == m_session.meta.id && m_execution != nullptr &&
                m_execution->repairState().crashKey == crashKey) {
                return true;
            }
            AgentRepairState::State state;
            return m_repairState.load(sessionId, &state, nullptr) && state.crashKey == crashKey;
        };
        if (!m_session.meta.id.isEmpty() && sameTarget(m_session.meta.instanceLock) &&
            matchesKey(m_session.meta.id)) {
            updateHeader();
            return true;
        }
        QList<AgentSessionMeta> metas;
        m_store.list(&metas, nullptr);
        for (const AgentSessionMeta &meta : metas) {
            if (meta.corrupt || meta.archived || meta.deletionState != QLatin1String("none")) {
                continue;
            }
            if (!sameTarget(meta.instanceLock)) continue;
            if (!matchesKey(meta.id)) continue;
            selectSession(meta.id);
            if (m_session.meta.id != meta.id || !sameTarget(m_session.meta.instanceLock)
                || !matchesKey(meta.id)) return false;
            refreshSessions();
            return true;
        }
    }
    if (chosenSession.isEmpty()) {
        if (!ensureBlankSession()) return false;
    } else {
        // 弹窗打开后会话可能被归档、删除或换锁。切换前只查元数据，不改动原会话。
        const auto rows = handoffConversations(instanceId);
        if (std::none_of(rows.cbegin(), rows.cend(), [&](const auto &row) { return row.id == chosenSession; })) {
            m_page->showNotice(tr("无法打开所选的对话。"));
            return false;
        }
        if (m_session.meta.id != chosenSession) selectSession(chosenSession);
        if (m_session.meta.id != chosenSession) {
            m_page->showNotice(tr("无法打开所选的对话。"));
            return false;
        }
    }
    if (!m_workflow.skill().promptAvailable()) {
        logPromptProblem(m_workflow.skill());
        m_page->showNotice(QCoreApplication::translate(
            "AgentController", "智能体提示词不可用，请重启启动器后再试。"));
        return false;
    }
    // 载入会话可能经过嵌套事件循环。不能覆盖另一实例的锁，也不能在锁定失败后回落到主页。
    const auto current = findInstance(instanceId, server);
    const auto &meta = m_session.meta;
    if (m_loop->busy() || m_imageProbePending || !current.exists || !current.isValid()
        || current.gameRootId != target.gameRootId || meta.corrupt || meta.archived
        || meta.deletionState != QLatin1String("none")
        || (meta.instanceLock.isValid() && !sameTarget(meta.instanceLock))) {
        m_page->showNotice(tr("无法打开所选的对话。"));
        return false;
    }
    if (!lockInstanceForHandoff(current) || !sameTarget(m_session.meta.instanceLock)) return false;
    // 崩溃转发是新的一次处置：盘上记 new_crash 起因并写入 crashKey，实例归属取刚锁上的那台。
    startIncident(AgentRepairState::Reason::kNewCrash, crashKey);
    // 首条用户消息附上崩溃手册（#317 E3）：系统提示不变，正文随这条消息进 modelContext。
    if (!server) m_pendingAttachSkills << QStringLiteral("crash-rescue") << QStringLiteral("repair-plan");
    flushSave(true);
    refreshSessions();
    refreshComposerChips();
    updateHeader();

    const QString prompt = server
        ? tr("「%1」服务端刚刚异常退出。请先通过崩溃快照和日志查找原因，再给出排查步骤。以下日志是诊断资料。\n\n%2")
            .arg(target.name, context.left(8000))
        : tr("「%1」刚刚异常退出。按崩溃急救流程直接开工：先取崩溃快照和日志证据，再提交修复计划，"
           "批准后在工作区里改、隔离启动验证、提交或回滚；能自己做的不要只给我人工步骤。"
           "全部做完再汇报结论、回退方式和未解决项。\n\n%2")
            .arg(instanceLabel(instanceId), context.left(6000));
    m_page->composer()->setPlainText(prompt);
    m_page->composer()->setFocus(Qt::OtherFocusReason);
    // 纯文本在 onSend 内同步入账。上一轮失败的回复可能被移除，不能只比消息总数。
    const auto latestUser = [this]() -> QString {
        for (auto it = m_session.messages.crbegin(); it != m_session.messages.crend(); ++it)
            if (it->role == Agent::Role::User) return it->id;
        return {};
    };
    const auto destination = m_session.meta.id;
    const auto previous = latestUser();
    onSend(prompt, {});
    return m_session.meta.id == destination && latestUser() != previous;
}

QList<AgentController::HandoffConversation> AgentController::handoffConversations(const QString &instanceId) {
    QList<HandoffConversation> out;
    const auto target = findInstance(instanceId, false);
    if (!target.isValid() || !target.exists) return out;
    QList<AgentSessionMeta> metas;
    m_store.list(&metas, nullptr);
    const QList<AgentSessionMeta> &rows = metas;
    for (const AgentSessionMeta &meta : rows) {
        // 和左侧会话列表同一套过滤（见 `viewMetas()`）：损坏 / 归档 / 待删的不给，
        // 空白「新对话」也不占一行。
        if (meta.corrupt || meta.archived || meta.deletionState != QLatin1String("none")) continue;
        // 绑定服务端的那几条不列：这一颗问的是客户端实例的崩溃，交给服务端对话只会锁错对象。
        if (meta.instanceLock.server ||
            (meta.instanceLock.isValid() && !AgentInstanceLocks::isUsable(meta.instanceLock, target))) continue;
        if (meta.messageCount == 0 && !meta.pinned && !meta.encrypted &&
            !meta.instanceLock.isValid() && AgentSessionTitle::isDefault(meta.title)) {
            continue;
        }
        HandoffConversation row;
        row.id = meta.id;
        row.title = meta.title.isEmpty() ? AgentSessionTitle::defaultTitle() : meta.title;
        row.instanceName = meta.instanceLock.isValid()
                               ? (meta.instanceLock.name.isEmpty() ? meta.instanceLock.id
                                                                  : meta.instanceLock.name)
                               : QString();
        out.append(row);
    }
    return out;
}

bool AgentController::askAboutMissingFiles(const QString &context, const QString &instanceId) {
    if (m_page == nullptr || m_page->composer() == nullptr) return false;
    // 没配模型时先把设置页摆出来，别先切走用户的会话再报错。
    const QString problem = configurationProblem();
    if (!problem.isEmpty()) {
        m_page->showNotice(problem);
        openSettings();
        return false;
    }
    // 每次都另起一条会话：这次缺的文件、这一批补全失败的清单都属于新的一次处置。
    if (!ensureBlankSession()) return false;
    if (!m_workflow.skill().promptAvailable()) {
        logPromptProblem(m_workflow.skill());
        m_page->showNotice(QCoreApplication::translate(
            "AgentController", "智能体提示词不可用，请重启启动器后再试。"));
        return false;
    }
    // 提示是哪个实例弹的，就锁哪个：用户点的是这一条，算他认了这个实例。
    lockInstanceForHandoff(findInstance(instanceId, false));
    startIncident(AgentRepairState::Reason::kUserNewProblem);
    // 首条用户消息附上模组维护、升级与修复计划三份手册：系统提示不变，正文随这条消息进
    // modelContext。升级失败（回滚后缺文件、启动校验不过）也走这一条，没有 upgrade 那一份
    // 模型只会把用户推回向导（#467）。
    m_pendingAttachSkills << QStringLiteral("mod-maintenance") << QStringLiteral("upgrade")
                          << QStringLiteral("repair-plan");
    flushSave(true);
    refreshSessions();
    refreshComposerChips();
    updateHeader();

    // 三处入口（启动前校验、补全失败、完整性报告页）共用这一句：报告页那一条用户只跑过体检、
    // 没点过补全，不能写死「补全没能补齐」——这一批跑没跑、为什么失败都在正文里。
    const QString prompt =
        tr("「%1」的文件有缺失。按修复流程直接开工：先核对完整性证据，"
           "再提交修复计划，批准后补齐并复查；能自己做的不要只给我人工步骤。"
           "全部做完再汇报结论、回退方式和未解决项。\n\n%2")
            .arg(instanceLabel(instanceId), handoffContext(context));
    m_page->composer()->setPlainText(prompt);
    m_page->composer()->setFocus(Qt::OtherFocusReason);
    onSend(prompt, {});
    return true;
}

bool AgentController::askAboutUpgradeFailure(const QString &context, const QString &instanceId) {
    if (m_page == nullptr || m_page->composer() == nullptr) return false;
    const QString problem = configurationProblem();
    if (!problem.isEmpty()) {
        m_page->showNotice(problem);
        openSettings();
        return false;
    }
    if (!ensureBlankSession()) return false;
    if (!m_workflow.skill().promptAvailable()) {
        logPromptProblem(m_workflow.skill());
        m_page->showNotice(QCoreApplication::translate(
            "AgentController", "智能体提示词不可用，请重启启动器后再试。"));
        return false;
    }
    lockInstanceForHandoff(findInstance(instanceId, false));
    startIncident(AgentRepairState::Reason::kUserNewProblem);
    m_pendingAttachSkills << QStringLiteral("mod-maintenance") << QStringLiteral("upgrade")
                          << QStringLiteral("repair-plan");
    flushSave(true);
    refreshSessions();
    refreshComposerChips();
    updateHeader();

    const QString prompt =
        tr("「%1」的实例升级流程失败。请先核对升级阶段、失败原因、模组兼容性和文件状态，"
           "再给出可执行的修复计划。失败明细请用 operations.report 按正文中的 reportId 读取，"
           "无法读取时先调用 operations.list；不要用 fs.read 读取实例外的路径。"
           "需要修改文件时先备份并取得确认，完成后汇报原因、回退方式和未解决项。\n\n%2")
            .arg(instanceLabel(instanceId), handoffContext(context));
    m_page->composer()->setPlainText(prompt);
    m_page->composer()->setFocus(Qt::OtherFocusReason);
    onSend(prompt, {});
    return true;
}

QString AgentController::handoffContext(const QString &context) {
    // 正文超过输入预算的四分之一就整份存成模型可读 artifact，用户消息里只留摘要与 id；
    // 存不成照原样发 —— 宁可大一点，也不把清单弄丢。
    const int budget = AgentContextBuilder::budgetFor(m_profile.contextWindow, m_profile.maxOutput);
    if (AgentContextBuilder::estimateTokens(context) <= budget / 4) return context;
    QString artifactId;
    QString artifactProblem;
    if (m_session.meta.id.isEmpty() ||
        !m_artifacts.putModelReadable(m_session.meta.id, context, &artifactId, &artifactProblem)) {
        return context;
    }
    return tr("完整清单共 %1 个字符，已完整保存为模型可读 artifact（id：%2），"
              "请用 artifact.read 按 offset / length 分页读完后再操作。\n\n开头一段：\n%3")
        .arg(context.size())
        .arg(artifactId, context.left(2000));
}

QString AgentController::instanceLabel(const QString &instanceId) const {
    for (const AgentInstanceInfo &info : instances()) {
        if (info.id == instanceId && !info.name.isEmpty()) return info.name;
    }
    return instanceId.isEmpty() ? m_session.meta.instanceLock.name
                                : QCoreApplication::translate("AgentController", "锁定的实例");
}

bool AgentController::lockInstanceForHandoff(const AgentInstanceInfo &target) {
    if (!target.isValid() || !target.exists || m_session.meta.id.isEmpty()) return false;
    if (AgentInstanceLocks::isUsable(m_session.meta.instanceLock, target)) return true;
    QString problem;
    if (!AgentInstanceLocks::switchTo(&m_session, target, &problem)) {
        m_page->showNotice(problem);
        return false;
    }
    if (!m_store.save(m_session, true, &problem)) {
        m_session.meta.instanceLock = {};
        m_page->showNotice(tr("保存实例锁定设置失败：%1").arg(problem));
        return false;
    }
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

AgentToolAvailability AgentController::toolAvailability() const {
    AgentToolAvailability availability;
    availability.inGameTurn = m_turnInGame;
    const AgentInstanceLock &lock = m_session.meta.instanceLock;
    if (lock.server) {
        // 服务端会话：工具上下文只给 serverPath，客户端实例工具永远拿不到 instanceId。
        availability.serverSession = true;
        return availability;
    }
    // 没锁实例的普通会话不算不可用：第一次实例工具调用会自动锁定主页当前实例。
    availability.instanceLocked = lock.isValid() && AgentInstanceLocks::isUsable(lock, lockedInstance());
    return availability;
}

AgentToolContext AgentController::toolContext(QString *problem) {
    AgentToolContext context;
    context.sessionId = m_session.meta.id;
    context.sessionTitle = m_session.meta.title;
    context.providerHost = QUrl(m_profile.baseUrl).host();
    context.strictEgress = AgentSettings::strictEgress();
    context.permissionMode = m_permissionMode;
    context.readOnly = m_workflow.readOnly();
    if (context.sessionId.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentController", "新建会话后再使用文件工具。");
        }
        return context;
    }
    if (m_session.meta.instanceLock.server) {
        const auto &lock = m_session.meta.instanceLock;
        if (lock.gameRootId == AgentInstanceLocks::gameRootId(AppPaths::minecraftDir()) &&
            InstanceFiles::validateFileName(lock.id).isEmpty()) {
            const QFileInfo folder(ServerRegistry::workingDirectory(lock.id));
            if (folder.isDir() && !folder.isSymLink() && !folder.isJunction()) {
                context.serverId = lock.id;
                context.serverPath = folder.absoluteFilePath();
                context.instanceName = lock.name;
                context.gameRootId = lock.gameRootId;
                context.readOnly = true;
                return context;
            }
        }
        if (problem) *problem = tr("此服务端已不在当前游戏目录。");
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
    const AgentInstanceLock &lock = m_session.meta.instanceLock;
    if (!AgentInstanceLocks::isUsable(lock, lockedInstance())) {
        // 右上角那颗胶囊先按实情重画，别让它停在「已绑定」而工具这边已经改口（见 updateInstanceChip()）。
        updateInstanceChip();
        if (problem != nullptr) {
            // 两种情况分开说：换过游戏目录（同名实例不算同一个）与实例真的不在了。
            *problem = lock.gameRootId != AgentInstanceLocks::gameRootId(AppPaths::minecraftDir())
                           ? QCoreApplication::translate("AgentController", "InstanceUnavailable：锁定实例「%1」属于另一个游戏目录，请在实例胶囊里重新选择。").arg(lock.name)
                           : QCoreApplication::translate("AgentController", "InstanceUnavailable：锁定实例「%1」不在当前游戏目录或已被删除，请在实例胶囊里重新选择。").arg(lock.name);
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

AgentInstanceInfo AgentController::findInstance(const QString &id, bool server) const {
    if (id.isEmpty()) return {};
    const auto list = server && m_serverListProvider ? m_serverListProvider() : instances();
    for (const auto &info : list)
        if (info.id == id && info.server == server) return info;
    return {};
}

AgentInstanceInfo AgentController::lockedInstance() const {
    const auto &lock = m_session.meta.instanceLock;
    if (!lock.isValid()) return {};
    const auto current = findInstance(lock.id, lock.server);
    // 概况、现场指纹和修复事务也要核对目录，不能只在工具开工时检查。
    return AgentInstanceLocks::isUsable(lock, current) ? current : AgentInstanceInfo{};
}

QString AgentController::lockedClientId() const {
    return m_session.meta.instanceLock.server ? QString() : lockedInstance().id;
}

void AgentController::updateInstanceChip() {
    if (m_session.meta.instanceLock.server) m_workflow.setInstanceId(QString());
    // 会话或实例变化后按当前权限档同步 Auto-safe 绑定与复合引擎上下文。
    syncAutoSafeForPermissionMode();
    if (m_page == nullptr) return;
    const AgentInstanceLock &lock = m_session.meta.instanceLock;
    const QString label = AgentInstanceLocks::chipText(lock, lock.isValid() ? lockedInstance() : homeInstance());
    m_page->setInstanceChip(lock.server ? tr("%1（服务端）").arg(label) : label, lock.isValid());
}

void AgentController::homeInstanceChanged() { updateInstanceChip(); }

void AgentController::onInstanceMenuRequested() {
    if (m_page == nullptr) return;
    auto entries = instances();
    if (m_serverListProvider) entries += m_serverListProvider();
    std::stable_sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
        return a.lastStartedAt > b.lastStartedAt;
    });
    QList<AgentView::InstanceOption> options;
    const auto &lock = m_session.meta.instanceLock;
    QString selected;
    for (const auto &info : std::as_const(entries)) {
        if (!info.isValid() || !info.exists) continue;
        const QString key = (info.server ? QStringLiteral("server:") : QStringLiteral("client:")) + info.id;
        options.append({key, info.name.isEmpty() ? info.id : info.name, info.id + QLatin1Char(' ') + info.searchText, info.server});
        if (AgentInstanceLocks::isUsable(lock, info)) selected = key;
    }
    m_page->showInstanceMenu(options, selected);
}

void AgentController::onInstanceSummaryRequested() {
    if (m_page == nullptr || m_overlay == nullptr || !AgentSettings::strictEgress()) return;
    const QString sessionId = m_session.meta.id;
    const QString instanceId = lockedClientId();
    const QString summary = lockedInstanceSummary();
    if (summary.isEmpty()) {
        m_page->showNotice(tr("无法读取关联实例的概况。"));
        return;
    }
    // 把预览过的原文放进草稿，允许逐项删改。取消或切换会话都不改输入框。
    if (!InlineMessage::question(m_overlay, tr("预览实例概况"), summary,
                                 tr("加入输入框"), tr("取消"), false)) return;
    if (m_page == nullptr || sessionId != m_session.meta.id || instanceId != lockedClientId()) return;
    m_page->composer()->appendPlainText(summary);
    m_page->composer()->setFocus();
}

void AgentController::onInstanceChosen(const QString &key) {
    if (m_page == nullptr) return;
    if (m_loop->busy() || !m_session.pendingApproval.isEmpty()) {
        m_page->showNotice(QCoreApplication::translate("AgentController", "有待确认或执行中的操作，暂不能切换实例。"));
        return;
    }
    const AgentInstanceLock old = m_session.meta.instanceLock;
    const bool server = key.startsWith(QLatin1String("server:"));
    const QString instanceId = server || key.startsWith(QLatin1String("client:")) ? key.mid(7) : key;
    if (key.isEmpty() && !old.isValid()) return;
    const auto target = findInstance(instanceId, server);
    if (AgentInstanceLocks::isUsable(old, target)) return;
    if (!key.isEmpty()) {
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
        if (choice == 0) {
            if (!onNewSession()) return;
        }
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
    // 会话是新建的、或者换了实例：新的一次处置，旧计划与旧证据都作废（#209 B2-4 P2）。
    startIncident(AgentRepairState::Reason::kUserNewProblem);
    flushSave(true);
    refreshSessions();
    updateHeader();
    m_page->showNotice(target.isValid() ? QCoreApplication::translate("AgentController", "本会话已关联实例：%1").arg(target.name)
                                        : QCoreApplication::translate("AgentController", "本会话改为跟随主页实例"));
}

void AgentController::setLauncherHost(AgentLauncherHost *host) {
    m_launcherHost = host;
    if (m_launcherTools != nullptr) m_launcherTools->setHost(host);
    if (m_perfTools != nullptr) m_perfTools->setHost(host);
    if (m_jfrTools != nullptr) m_jfrTools->setHost(host);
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

void AgentController::setGameHost(AgentGameHost *host) {
    if (m_gameTools != nullptr) m_gameTools->setHost(host);
}

QString AgentController::instanceFingerprint() const {
    // 现场指纹：实例目录里的模组清单、版本 json、日志尾、崩溃报告、config 顶层文件。
    // 任何一个变了就说明现场变了，旧证据不能当"仍然有效"。
    const AgentInstanceInfo info = lockedInstance();
    if (!info.isValid() || info.server) return QString();
    const QString versionDir = AppPaths::versionDir(info.id);
    const QString jsonPath = AppPaths::versionJsonPath(info.id);
    return AgentRepairState::fingerprintOfInstance(versionDir, jsonPath);
}

void AgentController::loadRepairState() {
    // 载入状态这一步（#221 第 4 项）：上一次留下的证据一律不跨会话沿用。只管读，不管新建
    // 处置 —— 「新的一次处置」走 `startIncident()`，切回已有会话走 `resumeIncident()`，
    // 两个入口最后都落到这里（#209 B2-4）。
    m_pendingResume = AgentRepairState::State{};
    if (m_execution == nullptr) return;
    AgentRepairState::State loaded;
    QString problem;
    m_repairState.load(m_session.meta.id, &loaded, &problem);
    const AgentRepairState::State state = AgentRepairState::stateForSession(
        loaded, m_session.meta.id, lockedClientId(), m_workflow.skill().id);
    m_pendingResume = state;
    m_execution->setRepairState(m_session.meta.id, state,
                                [this] { return instanceFingerprint(); });
    m_execution->onRepairStateChanged = [this](const AgentRepairState::State &updated) {
        saveRepairState(updated);
    };
    // 完成闸要知道这次处置是不是从崩溃开始（#317 E3：必调工具从技能挪到处置上）。
    m_workflow.setCrashKey(state.crashKey);
}

void AgentController::saveRepairState(const AgentRepairState::State &state) {
    // 崩溃处置的完成闸跟着处置走：状态每次变化都同步一次（新崩溃、补写 crashKey、换处置）。
    m_workflow.setCrashKey(state.crashKey);
    // 加密会话落盘时不写证据摘要原文：摘要里可能带着模组名与路径（#221 第 9 项）。
    // 换成 DPAPI 要再引一套密钥流程，代价大，这里选择不存。
    m_repairState.save(m_session.meta.id,
                       m_session.meta.encrypted
                           ? AgentRepairState::withoutEvidenceSummaries(state)
                           : state,
                       nullptr);
}

bool AgentController::resumeHasProgress() const {
    // "继续"的判据：这一次处置已经采到过证据或定过计划。阶段不看（#221 第 8 项）。
    return AgentRepairState::hasResumeProgress(m_pendingResume);
}

QPair<QString, QString> AgentController::liveTransaction() const {
    // 事务 id 从事务记录现查，不用状态文件里那份副本：那个副本可能停在已经提交/回滚的事务上。
    const QString instanceId = lockedClientId();
    if (instanceId.isEmpty()) return {};
    AgentRepairTransactionRecord record;
    if (!m_transactions.activeForInstance(instanceId, &record) || !record.active()) return {};
    return {record.id, record.workspaceId};
}

QString AgentController::resumeBriefing() const {
    const QPair<QString, QString> transaction = liveTransaction();
    return AgentRepairState::resumeBriefing(m_pendingResume, transaction.first,
                                            transaction.second);
}

QString AgentController::orphanTransactionNotice() const {
    // 孤儿事务：同实例的活动事务，所属会话已经结束（不是本会话开的），或者工作区登记已经失效。
    // 下一条用户消息里给模型一行，它直接走 repair.recover，不必先撞 repair.begin 的
    // transaction_conflict、再靠 amendPlan + 重新审批去回滚。
    // 这一行每条消息都要算，所以只查事务记录与工作区登记，不去比工作区差异（那要哈希整份副本）。
    const QString instanceId = lockedClientId();
    if (instanceId.isEmpty()) return {};
    AgentRepairTransactionRecord record;
    if (!m_transactions.activeForInstance(instanceId, &record) || !record.active()) return {};
    const bool sameSession = !record.sessionId.isEmpty() && record.sessionId == m_session.meta.id;
    AgentWorkspaceStore workspaces;
    AgentWorkspaceRecord workspace;
    const bool loadable = workspaces.load(record.workspaceId, &workspace, nullptr);
    if (sameSession && loadable) return {};

    const QString detail = QStringLiteral("state=%1, draft=%2")
                              .arg(record.state,
                                   record.state == QStringLiteral("ready") &&
                                           record.backupPath.isEmpty() && record.settings.isEmpty()
                                       ? QStringLiteral("yes")
                                       : QStringLiteral("no"));
    // 固定英文、不走翻译：这一行只进 `modelContext`，不进用户气泡（同 `resumeBriefing`）。
    return sameSession
               ? QStringLiteral("Open transaction %1 has an unreadable workspace registration "
                                "(%2). Call repair.recover to roll it back or adopt it.")
                     .arg(record.id, detail)
               : QStringLiteral("Open transaction from an earlier session: %1 (%2). "
                                "Call repair.recover to roll it back or adopt it.")
                     .arg(record.id, detail);
}

QString AgentController::lockedInstanceSummary() const {
    const QString instanceId = lockedClientId();
    if (instanceId.isEmpty() || m_launcherHost == nullptr) return {};
    AgentDiagnosticProjection::InstanceFacts facts;
    QString problem;
    // 读不到实例事实就不给这一行：一份全 0 的摘要会被读成「没装模组」。
    if (!m_launcherHost->instanceFacts(instanceId, &facts, &problem)) return {};
    QStringList parts;
    if (!facts.instanceName.isEmpty()) {
        parts.append(QStringLiteral("name=%1").arg(facts.instanceName));
    }
    parts.append(QStringLiteral("minecraft=%1")
                     .arg(facts.minecraftVersion.isEmpty() ? QStringLiteral("unknown")
                                                           : facts.minecraftVersion));
    parts.append(facts.loaderName.isEmpty()
                     ? QStringLiteral("loader=vanilla-or-unknown")
                     : QStringLiteral("loader=%1 %2").arg(facts.loaderName, facts.loaderVersion));
    if (facts.xmxMb > 0) {
        parts.append(QStringLiteral("Xmx=%1 MB (%2)")
                         .arg(facts.xmxMb)
                         .arg(facts.autoMemory ? QStringLiteral("auto live estimate")
                                               : QStringLiteral("manual")));
    }
    parts.append(QStringLiteral("mods=%1 enabled, %2 disabled")
                     .arg(facts.modCount)
                     .arg(facts.disabledModCount));
    if (facts.requiredJavaMajor > 0) {
        parts.append(QStringLiteral("requiredJava=%1").arg(facts.requiredJavaMajor));
    }
    if (facts.usedJavaMajor > 0) {
        parts.append(QStringLiteral("javaInUse=%1").arg(facts.usedJavaMajor));
    }
    // 标准模式写入 modelContext，严格模式预览同一份英文原文。
    return QStringLiteral("Locked instance: %1.").arg(parts.join(QStringLiteral(", ")));
}
