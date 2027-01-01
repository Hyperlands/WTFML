/**
 * @file ServerRunController.cpp
 * @brief 起 / 停 / 强杀 / 退出之后（见 .hpp 那段）。
 *
 * 这一片是**接线**，不是判据："谁在什么时候按了什么 → 调哪一个"，以及"崩了之后要不要
 * 再拉起来"。判据全在 `ServerRun.hpp` 与 `ServerRestart.hpp`。
 */

#include "controllers/ServerRunController.hpp"
#include <QCoreApplication>

#include "InlineMessage.hpp"
#include "MainWindow.hpp"
#include "MainWindowUI.hpp"
#include "OverlayHost.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/AgentController.hpp"
#include "controllers/ServerWorkspaceController.hpp"
#include "controllers/ServerSettingsPageController.hpp"
#include "download/ServerInstall.hpp"
#include "manage/VersionManager.hpp"
#include "server/ServerRegistry.hpp"
#include "server/ServerRestart.hpp"
#include "server/ServerRun.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "settings/LauncherSettings.hpp"
#include "tools/FileHash.hpp"
#include "util/SecretRedactor.hpp"
#include "agent/AgentInstanceLock.hpp"
#include "util/AppPaths.hpp"
#include "util/SystemMemory.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QSettings>
#include <QTabWidget>
#include <QTimer>
#include <QUuid>
#include <utility>

namespace {
QString lastLaunchKey(const QString &serverId) {
    return QStringLiteral("ServerLaunch/%1").arg(
        AgentInstanceLocks::gameRootId(AppPaths::serverDir(serverId)).section(QLatin1Char(':'), 1));
}
}  // namespace

qint64 ServerRunController::lastLaunchMs(const QString &serverId) {
    const QSettings settings;
    const QVariant value = settings.value(lastLaunchKey(serverId));
#ifdef Q_OS_LINUX
    // 旧键只用于恢复列表排序。实例锁及崩溃交接始终要求新目录标识。
    if (!value.isValid()) {
        const auto path = QDir::cleanPath(QDir(AppPaths::serverDir(serverId)).absolutePath()).toLower();
        const auto oldKey = QCryptographicHash::hash(path.toUtf8(), QCryptographicHash::Sha256).toHex();
        return settings.value(QStringLiteral("ServerLaunch/") + QString::fromLatin1(oldKey)).toLongLong();
    }
#endif
    return value.toLongLong();
}

ServerRunController::ServerRunController(MainWindow *owner) : QObject(owner), m_owner(*owner) {
    connect(m_owner.m_serverWorkspace, &ServerWorkspaceController::connectionChanged, this,
            [this](const QString &id) {
                if (!id.isEmpty()) {
                    const auto *process = m_owner.m_serverWorkspace->process(id);
                    if (!process || process->isManaged() || process->isRunning()) return;
                    // 后台进程在就绪前消失，收不到正常的退出帧。只取消这一台的等待。
                    m_stopRequested.remove(id);
                    m_startedAt.remove(id);
                    const auto task = m_startupTasks.take(id);
                    if (task != Tasks::invalidTaskId()) m_owner.m_activityCenter->tasks()->cancel(task);
                    return;
                }
                // 空 ID 表示原工作区已断开。旧目录的停止标记和重启次数不能套到同名服务端上。
                m_stopRequested.clear();
                m_startedAt.clear();
                m_restartAttempts.clear();
                m_restartPending.clear();
                // 只结束本窗口的启动等待。后台会话继续启动，回到原目录可重新接入。
                const auto previous = std::exchange(m_startupTasks, {});
                for (const auto task : previous) {
                    if (task != Tasks::invalidTaskId()) m_owner.m_activityCenter->tasks()->cancel(task);
                }
            });
}

void ServerRunController::setFileBusy(const QString &serverId, bool busy) {
    if (serverId.isEmpty()) {
        return;
    }
    if (busy) {
        m_fileBusy.insert(serverId);
    } else {
        m_fileBusy.remove(serverId);
    }
}

void ServerRunController::start(const QString &serverId, bool automatic) {
    if (serverId.isEmpty() || m_startupTasks.contains(serverId)) {
        return;
    }
    // 闸⓪：这一份的世界正在备份 / 还原。那一趟现在读 / 换的正是这个世界目录 —— 这时候
    // 起服，它读写到的是"一半新一半旧"的存档，收尾还会把那几份文件当成新内容再盖一遍。
    if (m_fileBusy.contains(serverId)) {
        if (automatic) {
            // 自动重启是它自己起的（用户没在等这一下），不弹窗，记一行就够。
            m_owner.appendLog(MainWindow::tr("%1 的世界正在备份或还原，本次未自动重启。").arg(serverId));
        } else {
            InlineMessage::information(
                m_owner.m_ui->overlay(), MainWindow::tr("暂时无法启动"),
                MainWindow::tr("世界存档正在备份或还原。请等待操作完成后再启动。"));
        }
        return;
    }
    // 闸①：装好了没有。判据是 `ServerRegistry::describe()`（= `ServerModel::isInstalled()`），
    // 和那一行上写着「未安装」的是同一个出处。
    const ServerRegistry::Entry entry = ServerRegistry::describe(serverId);
    if (!entry.installed) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("服务端暂时无法启动"),
                               entry.launchJarProblem.isEmpty() ? ServerRun::notInstalledMessage() : entry.launchJarProblem);
        return;
    }
    m_owner.m_serverWorkspace->restoreManaged({serverId});
    const QPointer<ServerRun::ServerProcess> process = m_owner.m_serverWorkspace->ensureProcess(serverId);
    if (process == nullptr) {
        return;
    }
    // 闸②：已经在跑了（同一行连点两下、或者右键菜单里又点了一次）。
    if (process->isRunning() || process->isManaged()) {
        m_owner.appendLog(MainWindow::tr("%1 已在运行。").arg(serverId));
        return;
    }
    // 外部脚本可在两次后台刷新之间开服。进入准备流程和实际启动前都核对启动世界。
    const auto occupied = MainWindow::tr("此服务端由外部程序运行，请先在原控制台停服。");
    if (ServerRegistry::worldLockedExternally(serverId)) {
        if (automatic) m_owner.appendLog(serverId + QStringLiteral(" · ") + occupied);
        else InlineMessage::information(m_owner.m_ui->overlay(), MainWindow::tr("外部运行"), occupied);
        return;
    }
    // 闸③：EULA。**只有用户自己勾了才写**（见 ensureServerEula）。
    // 同意框会处理界面事件，先占住这一台的启动位置。
    const QString root = AppPaths::minecraftDir();
    const auto stillStarting = [&](Tasks::TaskId expected) {
        return process && AppPaths::minecraftDir() == root &&
            m_owner.m_serverWorkspace->process(serverId) == process.data() &&
            m_startupTasks.contains(serverId) && m_startupTasks.value(serverId) == expected;
    };
    m_startupTasks.insert(serverId, Tasks::invalidTaskId());
    m_owner.updateServerRow(serverId);
    m_owner.m_serverSettings->refreshRunStateIfShowing(serverId);
    const bool accepted = m_owner.ensureServerEula(serverId);
    if (!stillStarting(Tasks::invalidTaskId())) return;
    if (!accepted) {
        m_startupTasks.remove(serverId);
        m_owner.updateServerRow(serverId);
        m_owner.m_serverSettings->refreshRunStateIfShowing(serverId);
        return;
    }
    // 用户亲手起的 = 新的一轮。自动重启必须沿用前一轮的计数（见 `ServerRestart::decide()`）。
    if (!automatic) {
        m_restartAttempts.remove(serverId);
    }
    m_stopRequested.remove(serverId);
    const QString shown = entry.name.isEmpty() ? serverId : entry.name;
    const Tasks::TaskId task = m_owner.beginTask(Tasks::TaskKind::ServerLaunch,
        MainWindow::tr("启动服务端 %1").arg(shown), serverId, {});
    auto *tasks = m_owner.m_activityCenter->tasks();
    m_startupTasks.insert(serverId, task);
    tasks->setDetail(task, MainWindow::tr("正在准备服务端启动参数…"));
    // 闸④：那条命令拼得出来吗（这一档要的信息在不在我们记的那一份里）。
    QString problem;
    const ServerInstall::Plan plan = m_owner.serverLaunchPlan(serverId, &problem);
    if (!plan.ok) {
        m_owner.finishTask(m_startupTasks.take(serverId), false, problem);
        m_owner.updateServerRow(serverId);
        m_owner.m_serverSettings->refreshRunStateIfShowing(serverId);
        InlineMessage::critical(m_owner.m_ui->overlay(), MainWindow::tr("无法启动此服务端"), problem);
        return;
    }
    const auto runtime = ServerRegistry::launchRuntimeVersion(entry);
    const int requiredJavaMajor = runtime.javaMajor > 0 ? runtime.javaMajor
        : m_owner.serverJavaMajor(runtime.gameVersion);
    if (!stillStarting(task)) return;
    const ServerModel::Info info = ServerRegistry::readMeta(serverId);
    // 脚本里的路径只供概览展示，连版本探测也会执行所指程序。手动启动与自动重启都只走 Java 设置。
    const bool autoJava = info.usesAutomaticJava(m_owner.m_javaSettings->autoSelectJava());
    const QString configuredJava = info.configuredJavaPath(m_owner.m_javaSettings->javaPath());
    QString javaReason;
    QString java;
    const bool directoryBlocked = QDir(entry.dirPath) != QDir(ServerRegistry::workingDirectory(serverId)) ||
        !QFileInfo(entry.dirPath).isDir() || m_fileBusy.contains(serverId);
    if (directoryBlocked) {
        javaReason = MainWindow::tr("服务端目录已变化或有文件操作在进行。请稍后重新启动。");
    } else if (autoJava && requiredJavaMajor == 0) {
        javaReason = runtime.gameVersion.isEmpty()
            ? MainWindow::tr("无法识别此服务端的 Minecraft 版本。请在服务端启动设置中指定 Java。")
            : MainWindow::tr("无法读取 Minecraft %1 的 Java 要求。请检查网络，或在服务端启动设置中指定 Java。")
                .arg(runtime.gameVersion);
    } else {
        const int selectedJavaMajor = autoJava && runtime.preferredJavaMajor > 0
            ? runtime.preferredJavaMajor : requiredJavaMajor;
        m_owner.m_javaSettings->serverJavaFor(selectedJavaMajor, configuredJava, autoJava, &java, &javaReason);
    }
    if (!stillStarting(task)) return;
#ifdef Q_OS_WIN
    const bool nativeConsole = info.usesNativeConsole(
        m_owner.m_settings->serverConsoleStyle() == ServerConsoleStyle::SystemNative);
    if (nativeConsole && QFileInfo(java).fileName().compare(QStringLiteral("javaw.exe"), Qt::CaseInsensitive) == 0) {
        const QString consoleJava = QFileInfo(java).dir().filePath(QStringLiteral("java.exe"));
        if (QFileInfo(consoleJava).isExecutable()) {
            java = consoleJava;
        } else {
            java.clear();
            javaReason = MainWindow::tr("使用原生命令行窗口需要 java.exe。请在启动设置中选择 Java。");
        }
    }
#else
    constexpr bool nativeConsole = false;
#endif
    if (java.isEmpty()) {
        m_owner.appendLog(MainWindow::tr("无法获取启动此服务端所需的 Java：%1").arg(javaReason));
        m_owner.finishTask(m_startupTasks.take(serverId), false, javaReason);
        m_owner.updateServerRow(serverId);
        m_owner.m_serverSettings->refreshRunStateIfShowing(serverId);
        if (!automatic) {
            InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法选择服务端 Java"), javaReason);
        }
        return;
    }
    m_owner.appendLog(MainWindow::tr("服务端启动使用 Java：%1").arg(QDir::toNativeSeparators(java)));

    // 那条命令 + 宽限那两个入参（模组数量 / 存档大小，见 ServerRun.hpp 那张表）。
    const int mods = m_owner.countServerMods(entry.dirPath);
    const auto &global = *m_owner.m_javaSettings;
    const auto usage = SystemMemory::read();
    const int suggested = GlobalJavaSettings::suggestXmxMb(usage.totalMb,
        usage.totalMb > 0 ? usage.availableMb : -1, mods);
    const auto heap = ServerRun::launchHeap(info, plan, global.autoMemory(), global.xmx(),
                                             global.usesDefaultMemory() ? 0 : global.xms(), suggested);
    const auto arguments = ServerRun::launchArguments(plan, heap.maximumMb,
        QProcess::splitCommand(info.jvmArguments), heap.initialMb);
    const qint64 worldBytes = m_owner.serverWorldBytes(entry.dirPath);
    const int gracefulMs = ServerRun::gracefulStopMs(mods, worldBytes);
    m_owner.appendLog(MainWindow::tr("启动服务端 %1：%2 个模组、存档 %3，停止时最多等待 %4 秒。")
                  .arg(shown)
                  .arg(mods)
                  .arg(FileHash::fileSizeText(worldBytes))
                  .arg(gracefulMs / 1000));
    if (!plan.note.isEmpty()) {
        // 那一档自己的补充说明（"第一趟要联网""入口是两张参数文件"…）——**唯一出处**，
        // 照抄，别在这儿另编一句。
        m_owner.appendLog(plan.note);
    }
    if (ServerRegistry::worldLockedExternally(serverId)) {
        m_owner.finishTask(m_startupTasks.take(serverId), false, occupied);
        m_owner.updateServerRow(serverId);
        m_owner.m_serverSettings->refreshRunStateIfShowing(serverId);
        return;
    }
    const auto startedAt = QDateTime::currentDateTime();
    m_startedAt.insert(serverId, startedAt);
    QSettings().setValue(lastLaunchKey(serverId), startedAt.toMSecsSinceEpoch());
    tasks->setDetail(task, MainWindow::tr("正在等待服务端就绪…"));
    process->startManaged(serverId, entry.dirPath, java, arguments, gracefulMs, nativeConsole);
}

void ServerRunController::stop(const QString &serverId) {
    ServerRun::ServerProcess *process = m_owner.m_serverWorkspace->process(serverId);
    if (process == nullptr || !process->isRunning()) {
        return;
    }
    if (process->wasReattached() && process->isConnecting()) {
        m_owner.appendLog(MainWindow::tr("%1 的控制台正在重连，连接后再停止服务端。").arg(serverId));
        return;
    }
    if (process->usesNativeConsole()) {
        InlineMessage::information(m_owner.m_ui->overlay(), MainWindow::tr("停止服务端"),
                                   MainWindow::tr("请在原生命令行窗口输入 stop，以保存存档并停止服务端。"));
        return;
    }
    // "这一次是我们让它停的"：退出回调要拿这个把 `Crash` 那一档排掉（见 `onServerExited`）。
    m_stopRequested.insert(serverId);
    if (process->requestStop()) {
        return;
    }
    // 普通停止不能升级为强制结束，未写入命令也不算用户主动停止。
    m_stopRequested.remove(serverId);
    m_owner.appendLog(MainWindow::tr("%1 的停止命令未发送。").arg(serverId));
}

void ServerRunController::forceKill(const QString &serverId) {
    const QPointer<ServerRun::ServerProcess> process = m_owner.m_serverWorkspace->process(serverId);
    if (!process || !process->isRunning() || !process->forceKillAllowed()) return;
    const QString dir = process->workingDirectory();
    const qint64 started = process->startedAtMs();
    // 确认框运行嵌套事件循环。原进程可能已退出，即便重启后仍复用同一个控制器也要作废。
    bool ended = false;
    QObject watch;
    connect(process, &ServerRun::ServerProcess::exited, &watch, [&ended] { ended = true; });
    if (!m_owner.isVisible() || m_owner.isMinimized()) m_owner.showFromAnotherInstance();
    const QString action = MainWindowUI::serverConsoleForceKillText();
    if (!InlineMessage::question(m_owner.m_ui->overlay(), action,
            MainWindow::tr("强制结束服务端「%1」可能丢失未保存的存档数据。确认强制结束？").arg(serverId),
            action, MainWindow::tr("取消"), /*defaultYes=*/false, /*destructive=*/true)) return;
    if (ended || !process || process != m_owner.m_serverWorkspace->process(serverId) ||
        process->workingDirectory() != dir || process->startedAtMs() != started ||
        !process->isRunning() || !process->forceKillAllowed()) return;
    // 以后台会话回报的 wasForceKilled() 为准，拒绝或失败不改变崩溃判断。
    process->forceKill();
}

bool ServerRunController::stopAndWait(const QString &serverId) {
    auto *process = m_owner.m_serverWorkspace->process(serverId);
    if (process == nullptr) {
        return false;
    }
    if (process->isRunning()) {
        m_stopRequested.insert(serverId);
    }
    return process->stopAndWait();
}

void ServerRunController::onReady(const QString &serverId) {
    if (m_stopRequested.contains(serverId)) {
        return;
    }
    if (const auto task = m_startupTasks.take(serverId); task != Tasks::invalidTaskId()) {
        m_owner.finishTask(task, true);
    }
}

void ServerRunController::onExited(const QString &serverId, int exitCode) {
    const ServerRun::ServerProcess *process = m_owner.m_serverWorkspace->process(serverId);
    const ServerRegistry::Entry entry = ServerRegistry::describe(serverId);
    const QString shown = entry.name.isEmpty() ? serverId : entry.name;
    // ---------- 这一次是怎么退的（重启策略）----------
    const bool userStopped = m_stopRequested.remove(serverId) > 0;
    const bool forceKilled = process != nullptr && process->wasForceKilled();
    const bool zeroStartupFailure = exitCode == 0 && process != nullptr
        && process->status() == ServerModel::Status::Crashed;
    const ServerRestart::Why why = zeroStartupFailure && !userStopped && !forceKilled
        ? ServerRestart::Why::Crash : ServerRestart::whyFor(userStopped, forceKilled, exitCode);
    // 跑够久（`kResetAfterSeconds()`）再崩算新的一轮：一台"每周崩一次"的服务端不该在
    // 第三次之后永远不再自动起来。
    const QDateTime startedAt = m_startedAt.take(serverId);
    if (startedAt.isValid()
        && startedAt.secsTo(QDateTime::currentDateTime())
               >= ServerRestart::kResetAfterSeconds) {
        m_restartAttempts.remove(serverId);
    }
    if (!ServerRestart::isAbnormal(why)) {
        // 正常退出 / 我们自己停的：这一轮结束，计数没必要留着。
        m_restartAttempts.remove(serverId);
    }
    if (const auto task = m_startupTasks.take(serverId); task != Tasks::invalidTaskId()) {
        if (userStopped) {
            m_owner.m_activityCenter->tasks()->cancel(task);
        } else {
            m_owner.finishTask(task, false,
                MainWindow::tr("服务端尚未就绪，进程已退出（退出码 %1）。").arg(exitCode));
        }
    }
    m_owner.updateServerRow(serverId);
    m_owner.updateServerConsole();
    m_owner.m_serverSettings->refreshRunStateIfShowing(serverId);
    // 退出帧到的时候状态多半已经翻成"已停止"了（`setStatus` 同值早退、不发信号），
    // 底栏那份进程数不能指望那次状态变化去重算 —— 这里补一发。
    m_owner.updateBottomBarRunState();
    if (exitCode == 0 && !zeroStartupFailure) {
        m_owner.appendLog(MainWindow::tr("%1 已退出。").arg(shown));
        return;
    }
    if (!ServerRestart::isAbnormal(why)) {
        const QString message = forceKilled ? MainWindow::tr("%1 已被强制结束。").arg(shown)
            : MainWindow::tr("%1 已停止（退出码 %2）。").arg(shown).arg(exitCode);
        m_owner.appendLog(message);
        return;
    }
    const QString exitReason = zeroStartupFailure ? MainWindow::tr("未完成启动（进程退出码 0）")
        : MainWindow::tr("异常退出（退出码 %1）").arg(exitCode);
    m_owner.appendLog(MainWindow::tr("%1：%2。").arg(shown, exitReason));
    // ---------- 崩了之后要不要自动拉起（重启策略 + 上限）----------
    //
    // 判据全在 `ServerRestart::decide()`（verify ZAF 一节钉死）。这一层只做两件事：
    // 把盘上记的策略读出来、按它的结论排那一发 `singleShot`。
    const ServerModel::Info info = ServerRegistry::readMeta(serverId);
    ServerRestart::Policy policy;
    policy.enabled = info.restartOnCrash;
    policy.maxAttempts = info.restartMaxAttempts;
    const int used = m_restartAttempts.value(serverId);
    const ServerRestart::Decision decision = ServerRestart::decide(policy, why, used);
    if (decision.restart) {
        m_restartAttempts.insert(serverId, used + 1);
        m_restartPending.insert(serverId);
        m_owner.appendLog(MainWindow::tr("%1：%2").arg(shown, decision.note));
        // 这一步**不弹**那张阻塞的预警卡：用户多半不在跟前，弹了他不点，重启就一直等着
        // 那层嵌套事件循环（"自动重启"变成"等用户回来才重启"）。日志里有原话，控制台里
        // 也有它退出前最后那几行。
        const QString root = AppPaths::minecraftDir();
        QTimer::singleShot(decision.delaySeconds * 1000, this, [this, serverId, shown, root] {
            if (AppPaths::minecraftDir() != root || !m_restartPending.contains(serverId)) return;
            m_restartPending.remove(serverId);
            const ServerRun::ServerProcess *fresh = m_owner.m_serverWorkspace->process(serverId);
            if (fresh != nullptr && fresh->isRunning()) {
                return;  // 用户在这几秒里自己又起来了
            }
            m_owner.appendLog(MainWindow::tr("%1：正在自动重启。").arg(shown));
            start(serverId, /*automatic=*/true);
        });
        return;
    }
    if (!decision.note.isEmpty()) {
        // 次数用完了：这一句必须说出来，不然用户会以为它还会自己起来。
        m_owner.appendLog(MainWindow::tr("%1：%2").arg(shown, decision.note));
    }
    const bool nativeConsole = process && process->usesNativeConsole();
    const QString message = (nativeConsole
        ? MainWindow::tr("「%1」%2。\n\n可从服务端设置的「日志」查看已写入磁盘的日志。")
        : MainWindow::tr("「%1」%2。\n\n右键该服务端并选择「打开控制台」，可查看退出前的日志。"))
        .arg(shown, exitReason);
    QStringList tail;
    qsizetype remaining = 6000;
    const QStringList lines = process != nullptr ? process->logLines() : QStringList();
    for (qsizetype i = lines.size(); i > 0 && remaining > 0 && tail.size() < 80; --i) {
        const QString line = SecretRedactor::redact(lines.at(i - 1)).right(remaining);
        tail.prepend(line);
        remaining -= line.size() + 1;
    }
    const QString details = nativeConsole
        ? MainWindow::tr("此服务端使用原生命令行窗口。请读取服务端目录中已写入的日志和崩溃报告。")
        : MainWindow::tr("退出前的控制台日志：\n%1").arg(tail.join(QLatin1Char('\n')));
    const QString question = SecretRedactor::redact(MainWindow::tr(
        "服务端：%1\n类型：%2\nMinecraft 版本：%3\n退出信息：%4\n\n%5")
        .arg(shown, ServerInstall::flavorName(entry.flavor), entry.gameVersion, exitReason, details));
    const QString root = AgentInstanceLocks::gameRootId(AppPaths::minecraftDir());
    const QString crashKey = QUuid::createUuid().toString(QUuid::WithoutBraces);
    // 后台控制台可能在套接字的就绪回调里报告退出。先让回调返回，再进入弹窗的事件循环。
    QTimer::singleShot(0, this, [this, serverId, root, crashKey, message, question] {
        showExitPrompt(serverId, root, crashKey, message, question);
    });
}

void ServerRunController::showExitPrompt(const QString &serverId, const QString &gameRootId,
                                         const QString &crashKey, const QString &message, const QString &question) {
    auto *overlay = m_owner.m_ui->overlay();
    if (overlay == nullptr) return;
    if (overlay->queueNotification([self = QPointer<ServerRunController>(this), serverId, gameRootId,
                                    crashKey, message, question] {
            if (self) self->showExitPrompt(serverId, gameRootId, crashKey, message, question);
        })) return;
    if (m_owner.m_agentController == nullptr || m_owner.m_ui->getTabWidget() == nullptr) {
        InlineMessage::warning(overlay, MainWindow::tr("此服务端已退出"), message);
        return;
    }
    InlineMessageBox box(MessageKind::Warning, MainWindow::tr("此服务端已退出"), message,
                         {MainWindow::tr("确定"), MainWindowUI::taskDetailAskAgentText()}, 0, -1);
    overlay->execPrompt(&box);
    if (box.clickedIndex() == 1) {
        m_owner.m_ui->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
        m_owner.m_agentController->askAboutCrash(question, serverId, crashKey, gameRootId);
    }
}
