#include "controllers/TaskDetailController.hpp"
#include "util/DiagnosticRedaction.hpp"

#include "InlineMessage.hpp"
#include "MainWindowUI.hpp"
#include "OverlayHost.hpp"
#include "TaskCenterPanel.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/CrashReportController.hpp"
#include "controllers/GameSessionController.hpp"
#include "GameLogWindow.hpp"
#include "diag/GameExitDiagnosis.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/VersionManager.hpp"
#include "server/ServerRegistry.hpp"
#include "tasks/TaskManager.hpp"
#include "util/AppPaths.hpp"

#include <QClipboard>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QSettings>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#include <utility>

TaskDetailController::TaskDetailController(ActivityCenterController *activity,
                                           CrashReportController *crash, VersionManager *versions,
                                           GameSessionController *sessions, OverlayHost *overlay,
                                           QWidget *pageParent, Host host, QObject *parent)
    : QObject(parent), m_activity(activity), m_crash(crash), m_versions(versions),
      m_sessions(sessions), m_overlay(overlay), m_pageParent(pageParent), m_host(std::move(host)) {
    // 这一页开着的时候账本**照样在动**（下载会跑完 / 失败、启动那几步会往前走、
    // 用户在别处把这一批取消了），而页上那一份 `TaskCenter::Item` 是点开那一刻的快照。
    // 只在"在这一页上按了某颗按钮"时才重摆的话，一个正在下载的任务在页上会永远停在
    // 40%，底下的调用早就收尾了；「取消」那颗按钮也还亮着（点了才发现已经没什么可取消）。
    // 这些信号照常收得到（开页不再是嵌套事件循环，主事件循环把它们照常转过来），
    // 重摆就会当场出现在屏幕上。
    //
    // NOTE: 只接账本这两条（`taskChanged` 每一发都来，所以走合并版）。页没开着时什么都不
    // 做（见 refreshOpenPage 的第一行），不会为了没人看的页一遍遍造控件。
    connect(activity->tasks(), &Tasks::TaskManager::taskChanged, this,
            [this](Tasks::TaskId) { scheduleRefreshOpenPage(); });
    connect(activity->tasks(), &Tasks::TaskManager::historyChanged, this,
            [this] { scheduleRefreshOpenPage(); });
}

void TaskDetailController::log(const QString &message) const {
    if (m_host.log) m_host.log(message);
}

bool TaskDetailController::fillItem(const QString &key, TaskCenter::Item *out) const {
    const QSet<Tasks::TaskId> crashRecordIds = m_crash->recordIds();
    const bool retryPayloadAvailable =
        m_versions != nullptr && m_versions->canRetryDownload();
    return m_activity->itemForKey(
        key, out,
        [this](const Tasks::TaskSnapshot &task) {
            return m_host.cancelWouldWork ? m_host.cancelWouldWork(task) : false;
        },
        retryPayloadAvailable, crashRecordIds);
}

void TaskDetailController::open(const QString &key) {
    if (m_overlay == nullptr) {
        return;
    }
    if (m_overlay->isOpen()) {
        // 已经有覆盖层开着（另一页、或者一条提示）。这一层不做页面栈 —— 和 `openPage()`
        // 返回 nullptr 是同一件事（见 OverlayHost.hpp 那段）。**这里不排下一轮**：点行的
        // 那一下人是看着面板点的，晚一轮再开等于"面板收起来了，页没开"。
        return;
    }
    if (m_page == nullptr) {
        m_page = new TaskDetailPage(m_pageParent);
        connect(m_page, &TaskDetailPage::actionRequested, this,
                [this](const QString &key, TaskDetailPage::Action action) { this->action(key, action); });
    }
    // 摆这一项要画的东西（先摆内容、再摆页：页一露出来就该是这一项的样子）。
    TaskCenter::Item item;
    if (!fillItem(key, &item)) {
        // 号早就没了（用户按过「清除已完成」，或者这一项是上一轮读盘读回来的历史）——
        // 页照开，摆一份空的就是了（页上会写"（没有名字的任务）"）。**不弹窗**：用户没做错
        // 什么，而且这一页本来就有个"我在看某一项"的位置。
        item.key = key;
    }
    m_page->setTask(item);
    // 归哪一颗选项卡：面板是从底栏中间那格弹出来的，而那一格**不属于任何一颗选项卡**
    // （底栏是 tabWidget 的兄弟）—— 所以 `ownerTab` 给 -1 = 开页那一刻的那一颗（见
    // OverlayHost 里 ownerTab 那一段；用户切走时这一页照样"收着"）。
    //
    // 这里用**非阻塞**的 `showPage()`：这一页自己不等任何结果，收页（返回箭头 /
    // 页上按 Esc / 别处要开新的一页）全由覆盖层自己收干净。以前走 `execPage()`，点一下
    // 任务那一行就卡在嵌套事件循环里，页开着的时候"下面"的每一句都要按那个循环分清楚。
    if (!m_overlay->showPage(m_page, TaskDetailPage::windowTitle())) {
        // 摆在门口那一下被抢了（另一页刚占上这一层）：什么都没发生，留一句日志
        // —— 用户点的这一下不该由他再点第二遍来找原因。
        log(tr("无法打开任务详情页：界面已被另一页占用。"));
    }
}

void TaskDetailController::action(const QString &key, TaskDetailPage::Action action) {
    switch (action) {
    case TaskDetailPage::Action::Pause: {
        TaskCenter::Item fresh;
        if (fillItem(key, &fresh) && fresh.capabilities.pause && m_host.pauseTask) m_host.pauseTask(key);
        break;
    }
    case TaskDetailPage::Action::RepairImport: {
        TaskCenter::Item fresh;
        if (fillItem(key, &fresh) && fresh.capabilities.repairImport && m_host.repairImport) {
            const auto task = m_activity->tasks()->snapshot(key.toULongLong());
            m_host.repairImport(task.targetId);
        }
        break;
    }
    case TaskDetailPage::Action::Recover: {
        TaskCenter::Item fresh;
        if (fillItem(key, &fresh) && fresh.capabilities.recover && m_host.recoverOperation) {
            m_host.recoverOperation(key);
        }
        break;
    }
    case TaskDetailPage::Action::Cancel:
        // 取消要**按这一项是谁**分派：服务端安装那一趟和版本/资源下载那一批不是同一份
        // 状态（一个自己跑 QProcess + 自己的元数据请求，一个走 `VersionManager` 的批次）。
        // 两边都无脑叫一遍的话，取消一次服务端安装会顺手把别人正在跑的下载掐掉 ——
        // 而下载那一批可能是用户在下载页上排的、跟这一项毫无关系。
        // **那一条分派留在主窗口**（它和 `cancelWouldWork()` 必须逐字对齐，见文件头）。
        if (m_host.cancelTask) m_host.cancelTask(key);
        break;
    case TaskDetailPage::Action::Retry:
        // 只认**这一项自己**那一批（`retryWouldWork()` 就是这条判据的唯一出处）：界面那边
        // 已经把不合条件的那颗按钮收起来了，这里是第二道闸 —— 页对象是**建一次留着**的，
        // 用户完全可能在页开着的时候又失败了一批，而按钮画的还是上一帧那份。
        // 同「取消」：那一条判据留在主窗口。
        if (m_host.retryTask) m_host.retryTask(key);
        break;
    case TaskDetailPage::Action::OpenLog:
        openLog(key);
        break;
    case TaskDetailPage::Action::OpenTarget:
        openTarget(key);
        break;
    case TaskDetailPage::Action::CopySummary:
        copySummary(key);
        break;
    case TaskDetailPage::Action::ExportReport:
        m_crash->exportReport(key);
        break;
    case TaskDetailPage::Action::OpenCrashDir:
        m_crash->openReportsDirectory();
        break;
    case TaskDetailPage::Action::AskAgent: {
        // 和崩溃卡片上「使用智能体询问」走同一条路：先摆二级弹窗（使用已有对话或新建对话），
        // 再另起一条崩溃急救会话（或切到用户挑的那条）并锁这次崩的实例。
        // 用户按「取消」⇒ 二级弹窗收掉，这页还在下面压着（回到上一级）。
        // 真要交给智能体时才把这一页收起来（那一路要在智能体页上弹 Auto-safe 问话，覆盖层得
        // 空出来），排到下一轮再叫 —— `evict()` 是请求，同一次调用里就开新东西会撞在还没让开的
        // 那一层上。
        const CrashReportController::AgentHandoff handoff = m_crash->agentHandoff(key);
        if (!handoff.available || !m_host.askAgent) {
            log(tr("这次退出没有留下可交给智能体的记录。"));
            break;
        }
        QString sessionId;
        if (m_host.pickAgentConversation && !m_host.pickAgentConversation(&sessionId)) {
            break;  // 「取消」：回到这一页
        }
        // 用户真的把它交给智能体了：排着还没摆的那张崩溃卡片不必再摆。
        m_crash->dropPendingDialog(key);
        if (m_overlay != nullptr && m_page != nullptr) m_overlay->evict();
        const auto ask = m_host.askAgent;
        const QString context = handoff.context;
        const QString instanceId = handoff.instanceId;
        const QString crashKey = handoff.crashKey;
        QTimer::singleShot(0, this, [ask, context, instanceId, crashKey, sessionId] {
            ask(context, instanceId, crashKey, sessionId);
        });
        return;  // 页已经收了，下面那一遍重摆没有对象
    }
    case TaskDetailPage::Action::OpenAgentSession: {
        TaskCenter::Item fresh;
        if (fillItem(key, &fresh) && fresh.capabilities.openAgentSession && m_host.openAgentSession) {
            m_host.openAgentSession(key);
            return;  // 页已让给智能体页（或弹了「会话不存在」），不再重摆这一页。
        }
        break;
    }
    }
    // 取消 / 重试都会让账本立刻动起来（终态信号是同步发的），这一页上那几行跟着重摆一遍
    // —— 不重摆的话用户看到的还是"正在进行"，而底下那一批已经收尾了。
    if (m_page != nullptr) {
        TaskCenter::Item fresh;
        if (fillItem(key, &fresh)) {
            m_page->setTask(fresh);
        }
    }
}

void TaskDetailController::openLog(const QString &key) {
    // 这里打开的是**启动器自己那次启动的日志**（`<exe 目录>/WTFML/logs/wtfml.log`），不是某一场
    // 游戏的日志窗。
    //
    // 理由：任务中心记的是**启动器干的活**（下载 / 安装 / 导入 / 启动这一段调度），那些话
    // 全在这份日志里；而 `GameLogWindow` 装的是**游戏进程的输出**，它是按会话号开的、
    // 会话结束就没了（见 GameSessionController 里那一份表）。拿一次"下载失败"去开游戏日志，
    // 开出来的多半是空的、或者上一次玩的那一场 —— 那比不开更让人糊涂。
    //
    // 「游戏异常退出」那一项另外给「打开日志」一个**明确的**去处：它就是下面这一段。
    bool parsed = false;
    // 行钥匙是 64 位的 `TaskId`（见 `ActivityCenterController::markViewed()` 那段的 NOTE）。
    const Tasks::TaskId id = key.toULongLong(&parsed);
    const int crashSessionId = parsed ? m_crash->sessionIdForTask(id) : 0;
    if (crashSessionId > 0) {
        // 这一项知道自己是**哪一场**。异常退出时日志窗不会自动关（见
        // `GameLogWindow::autoCloseOnExit()`），所以它多半还在 —— 抬到前面来，而不是去开
        // 启动器自己那份日志（那里面只有调度那几句，看不到游戏说了什么）。
        if (GameLogWindow *window = m_sessions->gameLogWindow(crashSessionId)) {
            window->show();
            window->raise();
            window->activateWindow();
            return;
        }
        InlineMessage::warning(
            m_overlay, tr("日志窗口已关闭"),
            tr("游戏日志窗口已关闭。可点击「导出错误报告」保存末尾错误日志（错误最多 %1 行，完整日志最多 %2 行）。")
                .arg(GameExitDiagnosis::kExcerptLineLimit)
                .arg(GameExitDiagnosis::kLogTailLineLimit));
        return;
    }
    const QString path = AppPaths::launcherLogPath();
    if (!QFile::exists(path)) {
        InlineMessage::warning(m_overlay, tr("暂无任务日志"), tr("本次启动尚未写入日志。"));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

namespace {

// 在探测目标之前做字面边界检查，防止历史路径触发对网络共享的访问。
// 再检查中间链接和真实路径。交给系统的是核验过的目录，不能是文件或快捷方式。
QString existingTargetDirectory(const QString &root, const QString &path) {
    if (root.isEmpty() || !QDir::isAbsolutePath(root)) return {};
    const QString relative = QDir(root).relativeFilePath(path);
    if (QDir::isAbsolutePath(relative) || relative == QLatin1String("..") ||
        relative.startsWith(QLatin1String("../")) || InstanceFiles::pathHasLinkComponent(root, relative)) return {};
    const QFileInfo info(path);
    if (info.isSymLink() || info.isJunction() || info.isShortcut() || !info.isDir() ||
        info.canonicalFilePath().isEmpty()) return {};
    const QString canonical = InstanceFiles::canonicalPath(path);
    return InstanceFiles::pathIsSameOrInside(root, canonical) ? canonical : QString();
}

}  // namespace

QString TaskDetailController::targetDirectory(const Tasks::TaskSnapshot &task) {
    const QString game = AppPaths::minecraftDir();
    const QString &target = task.targetId;
    if (target.isEmpty()) return existingTargetDirectory(game, game);
    if (task.kind == Tasks::TaskKind::Download && QDir::isAbsolutePath(target)) {
        const QString path = QDir::fromNativeSeparators(target);
        if (path.startsWith(QLatin1Char(':')) || path.contains(QChar::Null) || path.contains(QLatin1Char('\\')) ||
            path.startsWith(QLatin1String("//")) || QDir::cleanPath(path) != path) return {};
#ifdef Q_OS_WIN
        if (path.size() < 3 || !path.at(0).isLetter() || path.mid(1, 2) != QLatin1String(":/") ||
            path.indexOf(QLatin1Char(':'), 2) >= 0) return {};
#endif
        // 当次直链下载来自保存对话框，允许临时另选目录。账本里的路径可被改写，重启后只信任已知根。
        if (!task.fromHistory) return existingTargetDirectory(path, path);
        const QStringList roots{game, QStandardPaths::writableLocation(QStandardPaths::DownloadLocation),
                                QSettings().value(QStringLiteral("Toolbox/DownloadDirectory")).toString()};
        for (const QString &root : roots) {
            const QString dir = existingTargetDirectory(root, path);
            if (!dir.isEmpty()) return dir;
        }
        return {};
    }
    if (!InstanceFiles::validatePathSegment(target).isEmpty()) return {};
    if (task.kind != Tasks::TaskKind::ServerLaunch) {
        const QString instance = existingTargetDirectory(game, AppPaths::versionDir(target));
        if (!instance.isEmpty()) return instance;
    }
    // 启动服务端按服务端 ID 查找。旧安装、备份记录也可能指向同名服务端。
    const QString server = existingTargetDirectory(game, AppPaths::serverDir(target));
    if (server.isEmpty()) return {};
    return existingTargetDirectory(server, ServerRegistry::workingDirectory(target));
}

void TaskDetailController::openTarget(const QString &key) {
    bool ok = false;
    const Tasks::TaskId id = key.toULongLong(&ok);
    if (!ok || !m_activity->tasks()->has(id)) return;
    const QString dir = targetDirectory(m_activity->tasks()->snapshot(id));
    if (dir.isEmpty()) {
        InlineMessage::warning(m_overlay, tr("无法打开目标位置"),
                               tr("目标目录不存在或无法安全打开。请检查游戏目录和下载目录设置。"));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
}

void TaskDetailController::copySummary(const QString &key) {
    TaskCenter::Item item;
    if (!fillItem(key, &item)) {
        return;
    }    // 摘要 = 这一页上那几行字，纯文本（贴到哪儿都读得下去）。**不带上整份日志**：
    QStringList lines;
    lines << QStringLiteral("%1: %2").arg(MainWindowUI::taskDetailStateText(item.state),
                                          item.title);
    if (item.startedAt.isValid() || item.finishedAt.isValid()) {
        lines << MainWindowUI::taskDetailTimeLineText(item.startedAt, item.finishedAt);
    }
    if (!item.detail.isEmpty()) {
        lines << item.detail;
    }
    if (!item.bytesText.isEmpty()) {
        lines << item.bytesText;
    }
    for (const TaskCenter::Step &raw : item.steps) {
        // 和面板/详情页同一套收尾归一（终态任务里不出现"仍在跑"的步骤）。
        const TaskCenter::Step step = TaskCenter::stepForTask(item.state, raw);
        lines << TaskCenter::stepMark(step.state) + QLatin1Char(' ') + step.name
                     + (step.note.isEmpty() ? QString() : QStringLiteral(" / ") + step.note);
    }
    if (!item.errorSummary.isEmpty()) {
        lines << QString() << item.errorSummary;
    }
    QGuiApplication::clipboard()->setText(DiagnosticRedaction::text(lines.join(QLatin1Char('\n'))));
    log(tr("此任务的摘要已复制到剪贴板。"));
}

void TaskDetailController::refreshOpenPage() {
    if (m_page == nullptr || !m_page->isVisible()) {
        return;
    }
    const QString key = m_page->taskKey();
    if (key.isEmpty()) {
        return;
    }
    TaskCenter::Item fresh;
    if (fillItem(key, &fresh)) {
        m_page->setTask(fresh);
        return;
    }
    // 号已经不在账本上了（「清除已完成」把行删掉了，或者这一页摆的是上一轮读盘的历史）。
    // **不弹窗、不自动关页**：页上那份快照仍然是"它当时是什么"，用户没做错什么 ——
    // 和 `open()` 里同一条理由。
}

void TaskDetailController::scheduleRefreshOpenPage() {
    if (m_page == nullptr || !m_page->isVisible() || m_refreshPending) {
        return;
    }
    m_refreshPending = true;
    QTimer::singleShot(0, this, [this]() {
        m_refreshPending = false;
        refreshOpenPage();
    });
}

