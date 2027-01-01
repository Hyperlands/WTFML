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
#include "server/ServerProcess.hpp"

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

#include <QCloseEvent>
#include <QSystemTrayIcon>

MainWindow::~MainWindow() {
    m_launchHistory->finishAllPlayTimes();
    if (m_gameSessionController->isKeepingLiveLogs())
        m_launcherManager->detachRunningGame();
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
    // 有没有「还在跑的会话 + 看得见的实时日志窗」：只读地问一句，旗子等真要关那一刻才立
    // （见下面那段）。它决定这一趟要不要把游戏进程交出去 —— 留着日志窗的那几份要接着收输出。
    // 「立即重启更新」不留日志窗：留着进程就不退出，换不了也起不来；游戏照常交出去，由新的那一份接回。
    const bool keepLiveLogs = !Update::exitPlan().restart && m_gameSessionController->liveLogWindowsOpen();
    const QList<LauncherManager::GameSession> games = m_launcherManager->runningGames();
    // 还在跑的那些服务端（键 = serverId，**按名字排序** —— 提示里报出来的名字每次都得是
    // 同一个顺序，不然同一件事两句话看着像两件事）。
    QStringList serverIds;
    QStringList nativeServerIds;
    for (const auto &id : m_serverWorkspace->runningServerIds()) {
        auto *process = m_serverWorkspace->process(id);
        (process->usesNativeConsole() ? nativeServerIds : serverIds).append(id);
    }
    const auto leaveNativeConsoles = [&] {
        for (const auto &id : nativeServerIds) m_serverWorkspace->detach(id);
        m_serverConsole->closeAll();
    };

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
            tr("正在校验登录并准备 Java。退出启动器将取消本次启动。\n\n确认退出？"),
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
                ? tr("整合包仍在安装。此时关闭启动器将取消安装，已下载的文件会保留。\n\n确认关闭？")
                : tr("整合包仍在安装。此时关闭启动器将取消安装，已下载的文件会保留。%1\n\n确认关闭？")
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

    QStringList runningNames;
    runningNames.reserve(games.size() + serverIds.size() + nativeServerIds.size());
    for (const LauncherManager::GameSession &game : games) {
        runningNames.append(tr("游戏：%1").arg(instanceDisplayName(game.versionId)));
    }
    for (const QString &id : serverIds + nativeServerIds) {
        const ServerRegistry::Entry entry = ServerRegistry::describe(id);
        runningNames.append(tr("服务端：%1").arg(entry.name.isEmpty() ? id : entry.name));
    }
    if (!runningNames.isEmpty()) {
        const int choice = InlineMessage::ask(
            m_ui->overlay(), MessageKind::Question, tr("仍有程序正在运行"),
            tr("%1\n\n关闭启动器后，游戏和服务端会继续运行。")
                .arg(runningNames.join(QStringLiteral("、"))),
            QStringList{tr("继续关闭"), tr("取消")}, 1, -1);
        if (choice < 0) {
            appendLog(tr("已暂缓关闭：仍有提示未处理，请处理后重新关闭。"));
            event->ignore();
            return;
        }
        if (choice != 0) {
            event->ignore();
            return;
        }
        // 先脱离所有子进程，再销毁主窗口，避免 QProcess 析构将它们结束。
        // **留着实时日志窗的那几份不交出去**：主窗关了、进程还在，会话表留着，日志窗接着收
        // 输出；进程真正退出时由 `~MainWindow()` 交出去（它认的是「保留实时日志」那面旗子）。
        if (!games.isEmpty() && !keepLiveLogs) {
            m_launchHistory->finishAllPlayTimes();
            m_launcherManager->detachRunningGame();
        }
        for (const QString &id : serverIds) m_serverWorkspace->detach(id);
        leaveNativeConsoles();
        appendLog(tr("已关闭启动器，运行中的游戏和服务端继续运行。"));
    }
    if (m_downloadQueue != nullptr) m_downloadQueue->cancelQueuedOnClose();
    m_multiplayer->shutdown();
    // 走到这里就是真要关了（前面每一条「取消」都 return 了）：先收掉不再实时的日志窗（会话已
    // 结束的那几扇、文件查看器），再按**此刻**还剩什么决定留不留实时日志。
    m_gameSessionController->closeIdleLogWindows();
    const bool keepingLogs = keepLiveLogs && m_gameSessionController->keepLiveLogsOnClose();
    if (keepLiveLogs && !keepingLogs && !games.isEmpty()) {
        // 确认期间那几扇实时日志窗自己关掉了（游戏退出、日志窗自动关闭）：这一趟不再保留日志，
        // 照旧把进程交出去 —— 不交的话窗口析构链会把还在跑的游戏结束掉。
        m_launchHistory->finishAllPlayTimes();
        m_launcherManager->detachRunningGame();
    }
    if (keepingLogs) {
        m_expandedForPrompt = false;
        if (m_tray != nullptr) m_tray->hide();
        if (m_versionManager->isModpackImporting()) m_versionManager->cancelActiveDownload();
    }
    leaveNativeConsoles();
    // 留着实时日志时只收起主窗，用户随时可以从日志窗口把它叫回来。
    if (!keepingLogs && WindowMotion::interceptClose(this, event, m_closeFog)) return;
    QMainWindow::closeEvent(event);
}
