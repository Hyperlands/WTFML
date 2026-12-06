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

#include "agent/AgentLaunchHost.hpp"
#include "agent/AgentModHost.hpp"
#include "agent/AgentModToolEngine.hpp"
#include "agent/AgentPlayToolEngine.hpp"
#include "agent/AgentRepairHost.hpp"
#include "agent/AgentRepairToolEngine.hpp"
#include "agent/AgentTestLaunchToolEngine.hpp"

#include "agent/AgentInstanceLock.hpp"
#include "agent/AgentRepairState.hpp"
#include "agent/AgentSessionLog.hpp"

#include "AgentViewTypes.hpp"
#include "InlineMessage.hpp"
#include "OverlayHost.hpp"

#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QFileInfo>
#include <QJsonObject>
#include <QUrl>

using namespace AgentControllerInternals;

bool AgentController::askAboutCrash(const QString &context, const QString &instanceId,
                                    const QString &crashKey) {
    if (m_page == nullptr || m_page->composer() == nullptr) return false;
    // 没配模型时先把设置页摆出来，别先切走用户的会话再报错。
    const QString problem = configurationProblem();
    if (!problem.isEmpty()) {
        m_page->showNotice(problem);
        openSettings();
        return false;
    }
    // 崩溃卡片判重（Q13）：锁定同一实例且 crashKey 相等的会话已存在时，切回去不新建。
    if (!crashKey.isEmpty() && !instanceId.isEmpty()) {
        const auto matchesKey = [&](const QString &sessionId) {
            if (sessionId.isEmpty()) return false;
            if (sessionId == m_session.meta.id && m_execution != nullptr &&
                m_execution->repairState().crashKey == crashKey) {
                return true;
            }
            AgentRepairState::State state;
            return m_repairState.load(sessionId, &state, nullptr) && state.crashKey == crashKey;
        };
        if (!m_session.meta.id.isEmpty() && m_session.meta.instanceLock.id == instanceId &&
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
            if (meta.instanceLock.id != instanceId) continue;
            if (!matchesKey(meta.id)) continue;
            selectSession(meta.id);
            refreshSessions();
            return true;
        }
    }
    // 其他情况另起一条会话：旧对话里的证据、计划和实例锁都属于另一次事故。
    if (!ensureBlankSession()) return false;
    const AgentSkill crash = AgentSkillRegistry::find(QStringLiteral("crash-rescue"));
    if (crash.id.isEmpty() || !crash.promptAvailable()) {
        logPromptProblem(crash);
        m_page->showNotice(QCoreApplication::translate(
            "AgentController", "崩溃急救模式的提示词不可用，请重启启动器后再试。"));
        return false;
    }
    if (m_workflow.skill().id != crash.id) {
        m_workflow.setSkill(crash);
    }
    m_session.meta.skill = crash.id;
    // 这次崩的是哪个实例，就锁哪个：用户点的是这张卡片，算他认了这个实例。
    lockCrashInstance(instanceId);
    // 崩溃转发是新的一次处置：盘上记 new_crash 起因并写入 crashKey，实例归属取刚锁上的那台。
    startIncident(AgentRepairState::Reason::kNewCrash, /*keepAutoSafe=*/false, crashKey);
    flushSave(true);
    refreshSessions();
    refreshChipBar();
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
    // 只有崩溃转发这条入口会问；那时技能一定是 crash-rescue（模组维护模式已随 #209 删除）。
    if (skill != QStringLiteral("crash-rescue")) return;
    if (m_autoSafe.enabled()) return;
    const int choice = InlineMessage::ask(
        m_overlay, MessageKind::Question,
        QCoreApplication::translate("AgentController", "是否开启 Auto-safe"),
        QCoreApplication::translate(
            "AgentController",
            "开启后，隔离副本内的修改与测试启动不再逐步确认，本次对话内持续有效；"
            "验证失败将自动回滚，修复应用到原实例前仍需确认一次。\n\n"
            "Java 路径、JVM 参数、恢复备份与存档写入始终逐次确认。\n\n"
            "不开启也可修复：批准修复计划后，计划内的步骤不再逐一确认。"),
        QStringList{QCoreApplication::translate("AgentController", "开启 Auto-safe"),
                    QCoreApplication::translate("AgentController", "逐步确认")},
        1 /* 默认落在「逐步确认」：这是 D12 的默认关 */, -1);
    if (choice != 0) return;
    if (!enableAutoSafeForCurrentSession()) {
        // 开着没反应是最糟的反馈：失败原因已经在 showNotice 里写过，这里再进日志留一条。
        AgentSessionLog::append(m_session.meta.id, QStringLiteral("autosafe"),
                                QStringLiteral("enable failed (from crash prompt)"));
    }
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
    context.skillId = m_workflow.skill().id;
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

void AgentController::homeInstanceChanged() { updateInstanceChip(); }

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
    // 载入状态这一步（#221 第 4 项）：上一次留下的证据一律不跨会话沿用。只管读，不管新建
    // 处置 —— 「新的一次处置」走 `startIncident()`，切回已有会话走 `resumeIncident()`，
    // 两个入口最后都落到这里（#209 B2-4）。
    m_pendingResume = AgentRepairState::State{};
    if (m_execution == nullptr) return;
    AgentRepairState::State loaded;
    QString problem;
    m_repairState.load(m_session.meta.id, &loaded, &problem);
    const AgentRepairState::State state = AgentRepairState::stateForSession(
        loaded, m_session.meta.id, lockedInstance().id, m_workflow.skill().id);
    m_pendingResume = state;
    m_execution->setRepairState(m_session.meta.id, state,
                                [this] { return instanceFingerprint(); });
    m_execution->onRepairStateChanged = [this](const AgentRepairState::State &updated) {
        saveRepairState(updated);
    };
}

void AgentController::saveRepairState(const AgentRepairState::State &state) {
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
    const QString instanceId = lockedInstance().id;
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
