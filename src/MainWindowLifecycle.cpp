/**
 * @file MainWindowLifecycle.cpp
 * @brief 窗口的生命周期：析构里那几趟必须等完的后台活、外框的原生消息、关窗那一刻。
 *
 * 【为什么单独一个翻译单元】
 *
 * 这三件事回答的是同一个问题："这个窗口要没了（或者正要没）的时候，还有什么不能半路
 * 丢下"。`~MainWindow()` 里那四趟线程（体检 / 备份 / 图标反查 / 检查更新）一条都不能
 * 少等 —— 少等就是 Qt 的 `QThread: Destroyed while thread is still running` 直接 abort；
 * `closeEvent()` 里是"还有东西在跑，真的要走吗"；`nativeEvent()` 是外框那两条消息。
 * 放在一个文件里，加一趟线程时那张单子（"这一层起的，析构里必须一个一个等过来"）就在
 * 眼前。
 *
 * 【判据不在这一层】
 *
 * 怎么等、等多久收在各控制器自己的 `shutdown()` / `waitForLookup()` 里；外框那两条
 * 消息怎么回在 `ui/WindowChrome`；"要不要问一句"的问句走 `InlineMessage::ask()`。
 */

#include "MainWindow.hpp"
#include "controllers/ServerConsoleController.hpp"

// Linux 移植：相邻头文件引用使用 Windows 路径分隔符，Linux 编译需改用正斜杠。
#include "../ui/HudWindow.hpp"
#include "../ui/InlineMessage.hpp"
#include "../ui/MainWindowUI.hpp"
#include "server/ServerProcess.hpp"
#include "settings/LauncherSettings.hpp"
#include "server/ServerRegistry.hpp"
// Linux 移植：相邻头文件引用使用 Windows 路径分隔符，Linux 编译需改用正斜杠。
#include "../ui/WindowChrome.hpp"
#include "controllers/DownloadQueueController.hpp"
#include "controllers/AgentController.hpp"
#include "controllers/AgentLauncherHostImpl.hpp"
#include "controllers/AgentGameHostImpl.hpp"
#include "controllers/GameAskController.hpp"
#include "controllers/AgentPlayHostImpl.hpp"
#include "agent/GameBridge.hpp"
#include "controllers/BackupController.hpp"
#include "controllers/DownloadBatchController.hpp"
#include "controllers/GameSessionController.hpp"
#include "controllers/InstanceIconController.hpp"
#include "controllers/InstanceUpdateCheckController.hpp"
#include "controllers/IntegrityController.hpp"
#include "manage/VersionManager.hpp"
#include "controllers/LaunchController.hpp"
#include "controllers/MultiplayerController.hpp"
#include "controllers/PresetController.hpp"
#include "controllers/ServerRunController.hpp"
#include "controllers/ServerWorkspaceController.hpp"
#include "controllers/ToolboxController.hpp"
#include "launcher/LauncherManager.hpp"
#include "update/UpdateInstall.hpp"
#include "util/LauncherInstance.hpp"

#include <QCloseEvent>
#include <QSystemTrayIcon>

MainWindow::~MainWindow() {
    m_launchHistory->finishAllPlayTimes();
    if (m_gameSessionController->isKeepingLiveLogs()) {
        m_launcherManager->detachRunningGame();
        for (const auto &id : m_serverWorkspace->runningServerIds()) m_serverWorkspace->detach(id);
    }
    if (m_agentController) m_agentController->shutdown();
    if (m_downloadBatches) m_downloadBatches->shutdown();
    // 日志窗没有父窗口。等事件循环退出后，在这里收掉仍由控制器跟踪的窗口。
    m_gameSessionController->closeAllGameLogWindows();
    // 服务端控制台同理：没有主窗（见 `ServerConsoleController::open()`），Qt 不会跟着这一层一起删。
    m_serverConsole->closeAll();
    // 体检那一趟可能还在跑（几千次 stat，慢盘上要好几秒）。**先把收手旗子举起来再等它**
    // —— worker 每比几条看一眼那面旗，看到就退（见 submitIntegrityCheck 里那段）。
    //
    // NOTE: 不等的话是**崩**，不是"悄悄漏一个线程"：m_integrityThread 的父对象是 this（下面
    // 这个对象要散了），而 Qt 对"QThread 还在跑、父对象却析构了"是直接 abort
    // （`QThread: Destroyed while thread is still running`）。
    m_integrityController->shutdown();
    // 工具箱里"算哈希"那一条也是 `QThread::create()` 出来的（父对象是 controller 自己，
    // 同一个坑，同一个收法）。
    m_toolboxController->shutdown();
    // 备份 / 还原那一趟同理。**这一趟没法中途收手**（见 .hpp 里 m_backupAbort 那段
    // —— 停下来只会留一个半截的包或者删了一半的目录），所以这里只能**等它跑完**：
    // 一个几百 MB 的实例快照要几十秒，关窗会晚这么多才真的关上。
    //
    // NOTE: 这一位真正的用处是"跑完之后别把结果排回一个正在拆的窗口" —— 引擎不读它。
    // NOTE: 不等的话同上：`m_backupThread` 的父对象是 this，Qt 直接 abort。
    m_backupController->shutdown();
    // 剩下两趟后台活。它们和上面那两趟是**同一个坑**：
    // `QThread::create()` 出来的这几个对象，父对象都是 this（下面这个对象要散了），而 Qt
    // 对"线程还在跑、父对象却析构了"是直接 abort。这两趟又都是**网络活** ——
    // · 图标反查：打开实例设置（或文件管理那几页）就起，几个 sha1 + 一发反查；
    // · 检查更新：点「检查更新」就起。
    // 关窗那一刻正卡在等响应上是最平常的一件事（`HttpClient` 那一条要等 15 秒）——
    // 不在这里等，那十几秒里关启动器就是崩一下。
    //
    // 这一段的规矩**照着这张单子来**：**这一层（或者这一层的子控制器）**起了的线程，
    // 析构里必须**一个一个等过来**。眼下是四条（体检 / 备份 / 图标反查 / 检查更新）——
    // 再加一趟就得多一条，加的时候连同这句一起改。四条都把"等"收进了各自的
    // 控制器（`shutdown()` / `waitForLookup()`），这里在 UI 析构前统一调用。
    // （`ServerPing::Pinger` 那八条不在这张单子上：它们的父对象是 Pinger，
    // 而 `~Pinger()` 自己就 abort+wait，见那边。）
    //
    // NOTE: 这两趟**没有收手旗子**（`InstanceIconLookup::lookup()` 和检查更新那一趟里头没有
    // "看着旗子退出来"的口子），所以这里只能**等它跑完** —— 卡在超时上的话，关窗就会
    // 晚那十几秒才真的关上。那比崩一下强（同一个取舍，见上面备份那一段）。
    // NOTE: 图标那一趟起它的线程父对象是**那个控制器**（不是这一层）——
    // 和"父对象是 this"是同一个坑（控制器也是 this 的子对象，一样要散），所以这一
    // 条照样得留：等的活儿在控制器里，等这一下得在这一层发。
    m_instanceIconController->waitForLookup();
    m_instanceUpdateCheck->waitForLookup();
    m_gameAsk.reset();  // 它拿着 m_hud
    delete m_hud;  // 无父窗口（见 MainWindowHud.cpp 文件头），Qt 不会顺手删
    delete m_ui;
}

bool MainWindow::nativeEvent(const QByteArray &eventType, void *message, qintptr *result) {
    // 外框那两条消息（WM_NCCALCSIZE / WM_NCHITTEST）转给 ui/WindowChrome —— 那一份的
    // 文件头把"为什么走这条路、为什么不走 Qt 那条 ExpandedClientAreaHint"写全了。
    //
    // 时机上多说一句：Qt 是在**处理这两条消息之前**把消息交到这里来的
    // （qwindowscontext.cpp 那句 `filterNativeEvent(platformWindow->window(), &msg, result)`
    // 排在它自己那个大 switch 前面），所以这里回的"这一条到此为止"是算数的 —— Qt 那套
    // 非客户区处理和我们自己的外框不会打架。
    WindowChrome *chrome = m_ui != nullptr ? m_ui->chrome() : nullptr;
    if (chrome != nullptr && chrome->handleNativeEvent(message, result)) {
        return true;
    }
    return QMainWindow::nativeEvent(eventType, message, result);
}

void MainWindow::closeEvent(QCloseEvent *event) {
    if (m_closeFog == WindowMotion::CloseFog::Running && !qGuiApp->isSavingSession()) {
        event->ignore();
        return;
    }
    // 窗口大小先落盘（节流那一发可能还没到点）；关窗被取消也无妨，值本来就该是这个。
    // 最小化关窗时用最后一次正常尺寸，避免把 Qt 当前几何写进设置。
    saveWindowSizeNow();
    // 合雾播完回来的这一趟：前面的确认、交出进程都已经做过，直接关。
    if (m_closeFog == WindowMotion::CloseFog::Done) {
        m_closeFog = WindowMotion::CloseFog::Idle;
        QMainWindow::closeEvent(event);
        return;
    }
    // 排在下面「取消本次启动」之前：在这里选了取消，正在进行的启动不受影响。
    if (m_multiplayer->roomOpen()) {
        const int choice = m_multiplayer->askQuit();
        if (choice < 0) appendLog(tr("已暂缓关闭：仍有提示未处理，请处理后重新关闭。"));
        if (choice != 0) {
            event->ignore();
            return;
        }
    }

    if (m_launchController->isStarting()) {
        const int choice = InlineMessage::ask(
            m_ui->overlay(), MessageKind::Question, tr("正在启动"),
            tr("正在校验登录并准备 Java。关闭主窗口将取消本次启动。\n\n确认关闭？"),
            QStringList{tr("取消启动并关闭"), tr("继续启动")}, 1, 0);
        if (choice < 0) {
            // `ask()` 回 -1 不是"用户选了继续启动"，而是**这一问根本没被摆出来**
            // （已经有一条提示开着；提示不叠提示，见 InlineMessage::ask）。那时候底下什么
            // 反馈都没有 —— 用户点关闭、窗口不动、也没有一句解释，只能再点一次。照旧不关
            // （启动还在半路），但把原因说出来；那条提示答完以后再点关闭会照常问。
            appendLog(tr("已暂缓关闭：仍有提示未处理，请处理后重新关闭。"));
            event->ignore();
            return;
        }
        if (choice != 0) {
            event->ignore();
            return;
        }
        m_launchController->abortStart(LaunchController::StartCancelSource::LauncherClosing);
    }

    // 共享下载器队列里还没开始的那几件（#355）：关闭时一律取消，不留到下次自动开跑
    // （参数里有 Java 路径、预设选择等；重启后自己开下也违背「不会自动下载」）。
    // 已让位的那件不算：它的恢复记录在盘上，下次照常可以继续。
    const int queuedTasks = m_downloadQueue != nullptr ? m_downloadQueue->queuedCount() : 0;
    const QString queuedLine =
        queuedTasks > 0 ? tr("还有 %1 项排队任务将被取消。").arg(queuedTasks) : QString();
    bool queuedAsked = false;

    if (m_versionManager != nullptr && m_versionManager->isModpackImporting()) {
        const QString text =
            queuedLine.isEmpty()
                ? tr("整合包仍在安装。关闭主窗口将取消安装，已下载的文件会保留。\n\n确认关闭？")
                : tr("整合包仍在安装。关闭主窗口将取消安装，已下载的文件会保留。%1\n\n确认关闭？")
                      .arg(queuedLine);
        const int choice = InlineMessage::ask(
            m_ui->overlay(), MessageKind::Question, tr("正在安装整合包"), text,
            QStringList{tr("取消并关闭"), tr("继续安装")}, 1, 0);
        if (choice < 0) {
            appendLog(tr("已暂缓关闭：仍有提示未处理，请处理后重新关闭。"));
            event->ignore();
            return;
        }
        if (choice != 0) {
            event->ignore();
            return;
        }
        queuedAsked = true;
    }

    if (!queuedLine.isEmpty() && !queuedAsked) {
        const int choice = InlineMessage::ask(
            m_ui->overlay(), MessageKind::Question, tr("仍有排队任务"),
            tr("%1关闭后需要重新发起。\n\n确认关闭？").arg(queuedLine),
            QStringList{tr("取消任务并关闭"), tr("取消")}, 1, 0);
        if (choice < 0) {
            appendLog(tr("已暂缓关闭：仍有提示未处理，请处理后重新关闭。"));
            event->ignore();
            return;
        }
        if (choice != 0) {
            event->ignore();
            return;
        }
    }

    // 前面的确认框会处理进程退出和窗口关闭事件。现在再取快照，取消时不改变窗口状态。
    // 立即重启更新要让出可执行文件，游戏和服务端继续独立运行。
    const bool restarting = Update::exitPlan().restart;
    const auto games = m_launcherManager->runningGames();
    const auto serverIds = m_serverWorkspace->runningServerIds();
    const auto externalIds = m_serverWorkspace->externalServerIds();
    bool hasLog = false;
    bool hasConsole = false;
    QStringList runningNames;
    runningNames.reserve(games.size() + serverIds.size() + externalIds.size());
    for (const LauncherManager::GameSession &game : games) {
        runningNames.append(tr("游戏：%1").arg(instanceDisplayName(game.versionId)));
        hasLog = hasLog || m_gameSessionController->isLogWindowVisible(game.sessionId);
    }
    for (const QString &id : serverIds) {
        const ServerRegistry::Entry entry = ServerRegistry::describe(id);
        runningNames.append(tr("服务端：%1").arg(entry.name.isEmpty() ? id : entry.name));
        hasConsole = hasConsole || m_serverConsole->hasLiveConsole(id);
    }
    for (const auto &id : externalIds) {
        const auto name = ServerRegistry::readMeta(id).name;
        runningNames.append(tr("服务端：%1（外部运行）").arg(name.isEmpty() ? id : name));
    }
    if (!runningNames.isEmpty()) {
        const bool background = !restarting && (hasLog || hasConsole);
        QString text;
        if (background) {
            if (hasLog && hasConsole) {
                text = tr("游戏日志窗口和服务端控制台将保持打开，启动器将在后台运行。");
            } else if (hasLog) {
                text = tr("游戏日志窗口将保持打开，启动器将在后台运行。");
            } else {
                text = tr("服务端控制台将保持打开，启动器将在后台运行。");
            }
            text += QLatin1Char('\n') + tr("双击启动器或选择「打开完整界面」即可返回。");
            text += QStringLiteral("\n\n") + tr("关闭主窗口后，以下程序会继续运行。");
        } else {
            text = tr("退出启动器后，以下程序会继续运行。");
        }
        text += QLatin1Char('\n') + runningNames.join(QLatin1Char('\n'));
        const int choice = InlineMessage::ask(
            m_ui->overlay(), MessageKind::Question, tr("仍有程序正在运行"), text,
            QStringList{background ? tr("关闭主窗口") : tr("退出启动器"), tr("取消")}, 1, -1);
        if (choice < 0) {
            appendLog(tr("已暂缓关闭：仍有提示未处理，请处理后重新关闭。"));
            event->ignore();
            return;
        }
        if (choice != 0) {
            event->ignore();
            return;
        }
    }
    if (m_downloadQueue != nullptr) m_downloadQueue->cancelQueuedOnClose();
    m_multiplayer->shutdown();
    // 确认期间会话可能结束。保留任一实时输出窗口时，继续维护全部会话、日志和命令通道。
    if (restarting) {
        m_gameSessionController->closeAllGameLogWindows();
        m_serverConsole->closeAll();
    } else {
        m_gameSessionController->closeIdleLogWindows();
    }
    const bool keepingLogs = !restarting && m_gameSessionController->keepLiveLogsOnClose(
        m_serverConsole->keepLiveConsolesOnClose());
    if (!runningNames.isEmpty()) {
        appendLog(keepingLogs ? tr("主窗口已关闭，启动器在后台运行。") : tr("正在退出启动器。"));
    }
    if (keepingLogs) {
        m_expandedForPrompt = false;
        if (m_tray != nullptr) m_tray->hide();
        if (m_versionManager->isModpackImporting()) m_versionManager->cancelActiveDownload();
    } else {
        LauncherInstance::stopListening();
        m_launchHistory->finishAllPlayTimes();
        m_launcherManager->detachRunningGame();
        for (const auto &id : m_serverWorkspace->runningServerIds()) m_serverWorkspace->detach(id);
    }
    if (!keepingLogs && WindowMotion::interceptClose(this, event, m_closeFog)) return;
    QMainWindow::closeEvent(event);
}
