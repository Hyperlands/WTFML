/**
 * @file MainWindowHud.cpp
 * @brief HUD 小窗与托盘的接线：HUD 和完整界面两种形态之间怎么切、谁收进托盘、谁置顶。
 *
 * 【两种形态】
 *
 * 同一个启动器只有一份状态（当前实例、账号、覆盖层），HUD（`ui/HudWindow`）只是另一扇入口。
 * 同一时刻只显示一种：`showHud()` 藏起完整界面，`expandToFull()` 藏起 HUD。`m_lastSurface`
 * 记最近一次在用哪一种，收进托盘、被「启动后」藏起来以后，托盘左键和游戏退出后的恢复都回到它。
 *
 * 【自动展开】
 *
 * 主覆盖层（`m_ui->overlay()`）要摆提示或页面时发 `aboutToOpen()`；当前形态是 HUD 就先展开完整界面，
 * 几百处弹在主覆盖层上的提示一处都不用改。只有微软登录卡摆在 HUD 自己的覆盖层（`loginOverlay()`）。
 *
 * 【退出】
 *
 * HUD 是无父窗口的 `Qt::Tool`（不占任务栏按钮），Qt 不把它算进「最后一个窗口关了就退出」。
 * HUD Alt+F4、托盘「退出」都走主窗口的 `closeEvent`（游戏在跑、正在安装那些确认都在那里），
 * 主窗口可能已经藏着，放行后需显式退出。还在显示实时日志时，由日志窗口决定退出时机。
 */

#include "MainWindow.hpp"

#include "download/ModNameIndex.hpp"
#include "download/ResourceStore.hpp"
#include "../ui/Theme.hpp"

// Linux 移植：相邻头文件引用使用 Windows 路径分隔符，Linux 编译需改用正斜杠。
#include "../ui/GlassPopover.hpp"
#include "../ui/HudConversation.hpp"
#include "../ui/HudScale.hpp"
#include "../ui/HudWindow.hpp"
#include "../ui/MainWindowUI.hpp"
#include "../ui/OverlayHost.hpp"
#include "../ui/TitleBar.hpp"
#include "auth/AuthManager.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/AgentController.hpp"
#include "controllers/AgentGameHostImpl.hpp"
#include "controllers/GameAskController.hpp"
#include "controllers/GameSessionController.hpp"
#include "controllers/HudInstanceOrder.hpp"
#include "controllers/PlayAfterInstall.hpp"
#include "controllers/ServerWorkspaceController.hpp"
#include "agent/AgentSettings.hpp"
#include "agent/GameBridge.hpp"
#include "launcher/LauncherManager.hpp"
#include "manage/ItemIcons.hpp"
#include "server/ServerRegistry.hpp"
#include "settings/LauncherSettings.hpp"
#include "tasks/TaskManager.hpp"

#include <QAbstractButton>
#include <QComboBox>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QMenu>
#include <QScreen>
#include <QSystemTrayIcon>
#include <QTabWidget>
#include <QTimer>

namespace {

/// 存下的位置还落在某块屏幕的可用区里吗（拔掉副屏、改分辨率之后可能不在了）。
bool anchorOnSomeScreen(const QPoint &anchor) {
    const QRect capsule = HudWindow::capsuleAt(anchor);
    for (const QScreen *screen : QGuiApplication::screens()) {
        if (screen->availableGeometry().contains(capsule)) return true;
    }
    return false;
}

}  // namespace

void MainWindow::setupHud() {
    m_hud = new HudWindow();
    // 失败行 / 会话收尾行的「打开完整界面」：展开并切到智能体页（#317 E6：HUD 跟随当前会话）。
    connect(m_hud, &HudWindow::expandRequested, this, [this] {
        expandToFull();
        m_ui->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
    });
    // 左上角品牌标是「回到完整界面」，不是「打开智能体」：回到进入 HUD 前停的那一页。
    connect(m_hud, &HudWindow::brandExpandRequested, this, [this] {
        const int returnTab = m_hudReturnTab;
        expandToFull();
        QTabWidget *tabs = m_ui->getTabWidget();
        if (tabs != nullptr && returnTab >= 0 && returnTab < tabs->count()) {
            tabs->setCurrentIndex(returnTab);
        }
    });
    connect(m_hud, &HudWindow::closeRequested, this, &MainWindow::quitFromSurface);
    connect(m_hud, &HudWindow::minimizeRequested, this, &MainWindow::minimizeToTray);
    // 和主页「设为当前实例」同一件事：下拉框就是唯一的「当前实例」。
    connect(m_hud, &HudWindow::instanceSelected, this, [this](const QString &id) {
        QComboBox *combo = m_ui->getInstalledVersionCombo();
        const int row = combo == nullptr ? -1 : combo->findData(id);
        if (row >= 0) combo->setCurrentIndex(row);
        refreshHudInstances();
    });
    connect(m_hud, &HudWindow::launchRequested, this, &MainWindow::launchFromHud);
    connect(m_hud, &HudWindow::downloadRequested, this, [this] {
        expandToFull();
        m_ui->getTabWidget()->setCurrentIndex(MainWindowUI::downloadTabIndex());
    });
    connect(m_hud, &HudWindow::dragFinished, this, [this] { m_settings->setHudAnchor(m_hud->anchor()); });
    m_hud->setAgentConfigured(m_agentController->isConfigured());
    connect(m_agentController, &AgentController::configuredChanged, m_hud, &HudWindow::setAgentConfigured);

    // ---- 输入框交给智能体：HUD 跟随智能体页当前会话（#317 E6） ----
    AgentController *agent = m_agentController;
    connect(agent, &AgentController::hudMessage, m_hud, &HudWindow::showAgentMessage);
    connect(agent, &AgentController::hudToolStatus, m_hud, &HudWindow::showToolStatus);  // 空串收起
    connect(agent, &AgentController::hudApproval, m_hud, &HudWindow::showApproval);
    connect(agent, &AgentController::hudApprovalHidden, m_hud, &HudWindow::hideApproval);
    connect(agent, &AgentController::hudStreaming, m_hud, &HudWindow::setAgentStreaming);
    connect(agent, &AgentController::hudNotice, m_hud, &HudWindow::showNotice);
    connect(agent, &AgentController::hudFailed, m_hud, &HudWindow::showAgentFailure);
    connect(agent, &AgentController::hudConversationReset, m_hud, &HudWindow::resetConversation);
    connect(agent, &AgentController::autoExecuted, m_hud,
            [this](const AgentApprovalPolicy::AutoExecutedRecord &record) {
                if (m_hud != nullptr && m_hud->isVisible()) {
                    m_hud->showNotice(
                        QCoreApplication::translate("AgentController", "已自动执行：%1")
                            .arg(record.summary));
                }
            });
    connect(m_hud, &HudWindow::submitted, this, [this](const QString &text) {
        m_agentController->sendFromHud(text);
    });
    connect(m_hud, &HudWindow::approvalAnswered, agent, &AgentController::approveFromHud);
    connect(m_hud, &HudWindow::approvalSessionAllowed, agent, &AgentController::approveSessionFromHud);
    connect(m_hud, &HudWindow::stopRequested, agent, &AgentController::stopFromHud);

    // ---- 「确认一次」之后的安装与启动：进度、结果从 PlayAfterInstall 来（HUD 不轮询任务账本） ----
    PlayAfterInstall *after = m_playAfterInstall;
    connect(after, &PlayAfterInstall::installProgress, m_hud, &HudWindow::setInstallProgress);
    connect(after, &PlayAfterInstall::installFailed, m_hud,
            [this](const QString &, const QString &reason) { m_hud->showAgentFailure(reason); });
    connect(after, &PlayAfterInstall::installCancelled, m_hud, [this] { m_hud->setInstallCancelled(); });
    connect(after, &PlayAfterInstall::launchProgress, m_hud, &HudWindow::setLaunchProgress);
    connect(after, &PlayAfterInstall::launchResult, m_hud,
            [this](const QString &, bool started, const QString &reason) { m_hud->setLaunchResult(started, reason); });
    // 装好了但没登录（#2）：对话说明「已装好，登录后自动启动」，浮层登录行只显示「尚未登录账号」+「登录」。
    connect(after, &PlayAfterInstall::launchNeedsLogin, m_hud, &HudWindow::setLaunchNeedsLogin);
    connect(m_hud, &HudWindow::loginRequested, this, [this] {
        if (m_authManager->loginInFlight()) return;  // 已经在等网页那边，别起第二趟
        m_authManager->loginMicrosoft();
    });

    // #11：胶囊显示的是主页当前选中的实例，主页那边一换就跟着换（不锁实例的会话才看得到）。
    if (QComboBox *home = m_ui->getInstalledVersionCombo()) {
        connect(home, &QComboBox::currentIndexChanged, this,
                [this] { m_agentController->homeInstanceChanged(); });
    }

    // 主覆盖层要弹东西：HUD 是当前形态就先展开（提示不能弹在看不见的窗口上）。
    OverlayHost *overlay = m_ui->overlay();
    connect(overlay, &OverlayHost::aboutToOpen, this, [this] {
        // #9：底栏那几块浮动面板（任务中心那一块是 `ActivityPopover`）是 Qt::Popup 独立窗口，
        // 永远压在主窗口里的提示上面。提示更要紧，先收掉它们（随时能重新点开）。
        GlassPopover::closeAllIn(this);
        if (activeSurface() == m_hud) {
            expandToFull();              // 里面会清掉 m_expandedForPrompt
            m_expandedForPrompt = true;  // #4：这一趟是被提示撑开的，提示收干净就回去
        }
        // 这一发在摆出来之前，提示开没开要等这一轮走完再看。
        QTimer::singleShot(0, this, &MainWindow::syncHudSwitchEnabled);
    });
    connect(overlay, &OverlayHost::promptOpened, this, [this] { syncHudSwitchEnabled(); });
    connect(overlay, &OverlayHost::promptClosed, this, [this] {
        syncHudSwitchEnabled();
        // #4：被撑开过就回 HUD。排到下一轮 —— 排着的通知 / 页面可能紧接着再弹一条，那一发
        // 会再走一遍 aboutToOpen（标记仍在），等真的收干净了再回来。
        QTimer::singleShot(0, this, [this] {
            if (!m_expandedForPrompt) return;
            OverlayHost *host = m_ui->overlay();
            if (host != nullptr && host->isOpen()) return;
            m_expandedForPrompt = false;
            showHud();
        });
    });

    TitleBar *bar = m_ui->titleBar();
    connect(bar, &TitleBar::hudRequested, this, &MainWindow::showHud);

    if (QComboBox *startup = m_ui->getStartupViewCombo()) {
        connect(startup, &QComboBox::currentIndexChanged, this, [this, startup] {
            m_settings->setStartupView(LauncherSettings::startupViewFromKey(startup->currentData().toString()));
        });
    }

    m_tray = new QSystemTrayIcon(QGuiApplication::windowIcon(), this);
    m_tray->setToolTip(QStringLiteral("WTFML"));
    auto *menu = new QMenu(this);
    menu->addAction(tr("打开 HUD"), this, &MainWindow::showHud);
    menu->addAction(HudWindow::tr("打开完整界面"), this, &MainWindow::expandToFull);
    menu->addSeparator();
    menu->addAction(tr("退出"), this, &MainWindow::quitFromSurface);
    m_tray->setContextMenu(menu);
    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger) restoreFromTray();
    });
    if (QSystemTrayIcon::isSystemTrayAvailable()) m_tray->show();

    // 游戏在跑时 HUD 不压在游戏窗口上。结束信号发出时会话可能还没从表里摘掉，排到下一轮再数。
    const auto syncPin = [this] {
        QTimer::singleShot(0, this, [this] { syncHudPinned(m_launcherManager->runningCount()); });
    };
    connect(m_launcherManager, &LauncherManager::gameStarted, this, syncPin);
    connect(m_launcherManager, &LauncherManager::gameFinished, this, syncPin);
    connect(m_launcherManager, &LauncherManager::adoptedSessionFinished, this, syncPin);

    // 点 ▷ 直接启动的结果：失败在下方浮层出一行原因；成功时若对话浮层正开着且不在进行中的状态，按启动成功收尾（停留后自动收起）。
    Tasks::TaskManager *tasks = m_activityCenter->tasks();
    connect(tasks, &Tasks::TaskManager::taskFinished, this, [this, tasks](Tasks::TaskId id, bool success) {
        if (activeSurface() != m_hud) return;
        // 装完自动启动 / 智能体启动的那一次由 PlayAfterInstall::launchResult 报给 HUD，这里不重复。
        if (m_playAfterInstall->ownsLaunchTask(id)) return;
        const Tasks::TaskSnapshot task = tasks->snapshot(id);
        if (task.kind != Tasks::TaskKind::Launch) return;
        if (success) {
            const HudAgentState st = m_hud->agentState();
            if (!m_hud->isConversationCollapsed() && m_hud->conversation()->hasContent() &&
                st != HudAgentState::Thinking && st != HudAgentState::Confirming &&
                st != HudAgentState::Installing && st != HudAgentState::Launching) {
                m_hud->setLaunchResult(true);
            }
            return;
        }
        if (m_hud->isVisible() && task.state == Tasks::TaskState::Failed) {
            m_hud->showLaunchFailure(task.errorSummary);
        }
    });

    refreshHudInstances();
    setupGameAsk();
}

void MainWindow::setupGameAsk() {
    // 游戏内提问（#204）：模组连上来的那一条线。通信本身在 `GameBridge`，这里把 `game.*` 工具的宿主
    // 接到智能体控制器上，把「游戏里问的一句」交给 `AgentController::sendFromGame()`，
    // 再把游戏起停告诉界面那一层（`GameAskController`：小方、分步卡片、点开的对话框）。
    // NOTE: 不带 Qt 父对象 —— 它由 unique_ptr 持有，两边都管就会删两次。
    m_gameBridge = std::make_unique<GameBridge>();
    m_agentGameHost = std::make_unique<AgentGameHostImpl>(m_gameBridge.get());
    if (m_agentController != nullptr) m_agentController->setGameHost(m_agentGameHost.get());
    GameBridge *bridge = m_gameBridge.get();
    connect(bridge, &GameBridge::asked, this,
            [this, bridge](const QString &sessionId, const QString &text, QJsonObject context) {
                if (m_agentController == nullptr) return;
                // 这一趟游戏跑的是哪个实例（会话键由 GameBridge::sessionKey() 给出，就是会话号）。
                const QString instanceId =
                    m_launcherManager->session(sessionId.toInt()).versionId;
                const QJsonObject viewing = m_gameAsk->viewingStep(sessionId);
                if (!viewing.isEmpty()) context.insert(QStringLiteral("viewingStep"), viewing);
                const QString reason =
                    m_agentController->sendFromGame(sessionId, instanceId, text, context);
                // 没能发出去（智能体正忙、没配模型接口等）：把原因发回游戏聊天栏，不能悄悄丢掉。
                // 小方旁边也写一行：聊天栏那句几秒就淡掉了。
                if (reason.isEmpty()) return;
                bridge->message(sessionId, reason);
                m_gameAsk->showProblem(sessionId, reason);
            });

    // 游戏里的 HUD 画多大：设置页的滑条和游戏里的 Ctrl + 滚轮都改 HudScale 那一个值，这里读盘、存盘。
    HudScale::setGamePercent(m_settings->gameAskScale());
    connect(HudScale::watch(), &HudScale::Watch::gamePercentChanged, m_settings, &LauncherSettings::setGameAskScale);
    m_gameAsk = std::make_unique<GameAskController>(m_agentController, bridge, m_hud, m_settings, [this] {
        if (activeSurface() == m_hud && !m_hud->isVisible()) showHud();
    });
    // 合成表上的物品图标：从前台那个实例的游戏本体与模组 jar 里画。
    m_gameAsk->setIconLoader([this](const QStringList &itemIds, std::function<void(const QHash<QString, QImage> &)> done) {
        ItemIcons::load(ItemIcons::jarsFor(m_gameAsk->frontInstanceId()), itemIds, GameAskOverlay::kIconSize, this,
                        std::move(done));
    });
    // 分步卡片的教程图片：模型只写编号，由智能体的挑图器下载（只放内存，不落盘）。
    m_gameAsk->setPictureLoader([this](const QString &id, std::function<void(const QImage &, const QString &)> done) {
        m_agentController->loadWebPicture(id, std::move(done));
    });
    connect(m_launcherManager, &LauncherManager::gameStarted, this, [this](int sessionId) {
        const LauncherManager::GameSession game = m_launcherManager->session(sessionId);
        m_gameAsk->gameStarted(sessionId, game.processId, game.versionId);
    });
    // 这一局在游戏里问的是哪条对话：记进会话账（`agentConversation` 一栏，明文），重开启动器
    // 接回这一局之后接着用同一条。一次游戏里换过对话也照样记最新的那一条。
    connect(m_agentController, &AgentController::gameSessionMapped, this,
            [this](const QString &gameSessionKey, const QString &conversationId) {
                bool ok = false;
                const int sessionId = gameSessionKey.toInt(&ok);
                if (ok && sessionId > 0) {
                    m_launcherManager->rememberAgentConversation(sessionId, conversationId);
                }
            });
    // 重开启动器后接回来的会话（#510）：切游戏目录时再接的那几份也走这一条。
    connect(m_launcherManager, &LauncherManager::adoptedSessionRestored, this,
            [this](int sessionId) { restoreGameAsk(sessionId); });
    // 启动那一趟的接回发生在构造函数前半段（`applyCurrentFolderToPaths()` 里），比建桥早：
    // 那几份的信号已经发过了，这里按会话表补一遍。
    for (const LauncherManager::GameSession &game : m_launcherManager->runningGames()) {
        if (game.adopted) restoreGameAsk(game.sessionId);
    }
}

void MainWindow::restoreGameAsk(int sessionId) {
    // 接回来的一局要按**当初**的端口与令牌把桥接状态摆回去：模组只认启动时拿到的环境变量，
    // 它每 5 秒重连一次，端口不对就永远连不上（见 GameBridge::restoreSession）。
    if (m_gameBridge == nullptr || m_gameAsk == nullptr) return;
    // 开关关着就不恢复：判据和启动那一刻 `LaunchController` 用的是同一个。没带模组的那些
    // （旧账、开关关着时启动的）账上本来就没有环境表，这里拿到空表就走开。
    if (!AgentSettings::gameAskEnabled()) return;
    const QMap<QString, QString> environment = m_launcherManager->adoptedEnvironment(sessionId);
    if (environment.isEmpty()) return;
    if (!m_gameBridge->restoreSession(GameBridge::sessionKey(sessionId), environment)) return;
    // 恢复成功：这一局和刚启动的那一局走同一条路（小方、步骤卡片、翻页、`/wtf` 照常）。
    const LauncherManager::GameSession game = m_launcherManager->session(sessionId);
    m_gameAsk->gameStarted(sessionId, game.processId, game.versionId);
    // 这一局上次问的是哪条对话也在账上（`agentConversation`）：还给智能体，接着问就落在同一条里。
    // 那条对话已经删了、归档了、打不开时不用在这里判 —— 下一次提问自己另起一条并记回来。
    if (m_agentController != nullptr) {
        m_agentController->rememberGameSession(GameBridge::sessionKey(sessionId),
                                               m_launcherManager->adoptedAgentConversation(sessionId));
    }
}

void MainWindow::showHud() {
    if (m_hud == nullptr) return;
    // 有提示等着回答：不藏起它，改为把完整界面摆到前面（托盘「打开 HUD」也走这里）。
    if (m_ui->overlay()->promptOpen()) {
        expandToFull();
        return;
    }
    m_gameAsk->leaveDialog();
    const bool wasVisible = m_hud->isVisible();
    m_lastSurface = m_hud;
    if (!wasVisible) {
        if (QTabWidget *tabs = m_ui->getTabWidget()) m_hudReturnTab = tabs->currentIndex();
        QPoint anchor = m_settings->hudAnchor();
        if (!m_settings->hasHudAnchor() || !anchorOnSomeScreen(anchor)) {
            anchor = HudWindow::defaultAnchor(screen()->availableGeometry());
        }
        m_hud->setAnchor(anchor);
    }
    hide();
    releaseHiddenCaches();
    refreshHudInstances();
    m_hud->setWindowOpacity(1.0);  // 退出时淡出过、又没退成的那一趟
    if (wasVisible) {
        m_hud->raise();
        m_hud->activateWindow();
    } else {
        m_hud->showAnimated();
    }
    if (!m_initialSkinLoadDone) {
        // 直接进 HUD 时主窗口从没上屏，没有首帧可等：HUD 先出来，下一轮再读皮肤 / 披风缓存。
        QTimer::singleShot(0, this, [this] { runInitialSkinLoad(); });
    }
}

void MainWindow::expandToFull() {
    // 用户自己展开的（托盘、W 标、标题栏、托盘「打开完整界面」）：这是他要的界面，
    // 后面就算有提示收掉，也不要把他拉回 HUD（#4）。
    m_expandedForPrompt = false;
    m_lastSurface = this;
    if (m_gameAsk != nullptr) m_gameAsk->leaveDialog();
    if (m_hud != nullptr && m_hud->isVisible()) m_hud->hide();
    setWindowState(windowState() & ~Qt::WindowMinimized);
    show();
    raise();
    activateWindow();
    ensureMainWindowOnScreen();
}

QWidget *MainWindow::activeSurface() const {
    if (m_lastSurface != nullptr) return m_lastSurface.data();
    return const_cast<MainWindow *>(this);
}

void MainWindow::launchInstance(const QString &id) {
    QComboBox *combo = m_ui->getInstalledVersionCombo();
    const int row = combo == nullptr ? -1 : combo->findData(id);
    if (row < 0) return;
    combo->setCurrentIndex(row);
    onStartButtonClicked();
}

bool MainWindow::startsInHud() const {
    return m_settings->startupView() == StartupView::Hud;
}

void MainWindow::minimizeToTray() {
    QWidget *surface = activeSurface();
    if (surface == m_hud) m_hud->collapseList();
    surface->hide();
    releaseHiddenCaches();
}

void MainWindow::releaseHiddenCaches() {
    if (m_resourceStore != nullptr) m_resourceStore->releaseMemoryCache();
    ModNameIndex::releaseLocal();
    Theme::releaseCachedImages();
}

void MainWindow::restoreFromTray() {
    if (activeSurface() == m_hud) {
        showHud();
    } else {
        expandToFull();
    }
}

void MainWindow::showFromAnotherInstance(const QString &file) {
    const bool returningFromLogs = m_gameSessionController->isKeepingLiveLogs();
    // 界面回来了，「保留实时日志」那一档就不作数了：之后新开的游戏照常自动弹日志窗。
    m_gameSessionController->resumeLiveLogs();
    if (returningFromLogs) {
        m_serverWorkspace->restoreManaged(ServerRegistry::serverIds());
        updateBottomBarRunState();
        updateInstanceTreeRunState();
    }
    // 关主窗那一刻把托盘收起来了（用户要的是「关掉启动器」）；界面回来就照常摆回去。
    if (m_tray != nullptr) m_tray->show();
    expandToFull();
    if (!file.isEmpty()) openExternalFile(file);
}

void MainWindow::refreshHudInstances() {
    if (m_hud == nullptr) return;
    QComboBox *combo = m_ui->getInstalledVersionCombo();
    const QString currentId = combo != nullptr ? combo->currentData().toString() : QString();
    QList<HudWindow::Instance> rows;
    for (const MainWindowUI::HomePickerInstance &row :
         HudInstanceOrder::sorted(currentFolderInstancePickerRows(currentId))) {
        rows.append(HudWindow::Instance{row.id, row.title, row.subtitle, row.icon,
                                        row.searchKeywords});
    }
    m_hud->setInstances(rows, currentId);
}

void MainWindow::launchFromHud(const QString &id) {
    if (!offlineIdentity() && !m_authManager->loggedIn()) {
        // 没有可用账号：登录卡摆在 HUD 里（loginOverlay()），登录成功后 onLoginSucceeded() 接着启动。
        m_hudPendingLaunchId = id;
        m_authManager->loginMicrosoft();
        return;
    }
    m_hud->setStarting(true);
    // onStartButtonClicked() 是同步路径、会转嵌套循环，不在按钮信号的栈里直接进。
    QTimer::singleShot(0, this, [this, id] {
        launchInstance(id);
        m_hud->setStarting(false);
    });
}

void MainWindow::syncHudPinned(int running) {
    if (m_hud != nullptr) m_hud->setPinned(running == 0);
}

void MainWindow::syncHudSwitchEnabled() {
    if (QAbstractButton *button = m_ui->titleBar()->hudButton()) {
        button->setEnabled(!m_ui->overlay()->promptOpen());
    }
}

void MainWindow::onAccountReady() {
    // #2：装好了才去登录的那一趟 —— HUD 那一行收掉，装完等着的那一个接着启动（只这一次）。
    if (m_hud != nullptr) m_hud->clearLaunchNeedsLogin();
    if (m_playAfterInstall != nullptr) m_playAfterInstall->onAccountReady();
}

void MainWindow::quitFromSurface() {
    const auto attempt = [this] {
        if (close()) {
            if (!m_gameSessionController->isKeepingLiveLogs()) QCoreApplication::quit();
            return;
        }
        // 没关成、也没有提示把完整界面摆出来：别让两种界面都不见。
        if (!isVisible()) showHud();
    };
    if (m_hud != nullptr && m_hud->isVisible()) {
        m_hud->fadeOut(attempt);
        return;
    }
    attempt();
}

OverlayHost *MainWindow::loginOverlay() const {
    return m_hud != nullptr && m_hud->isVisible() ? m_hud->overlay() : m_ui->overlay();
}
