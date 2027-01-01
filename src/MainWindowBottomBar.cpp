/**
 * @file MainWindowBottomBar.cpp
 * @brief 底栏那一行的投影：同步等待、全局忙态、「正在跑」那三色方块、三根进度条。
 *
 * 【为什么单独一个翻译单元】
 *
 * 这一片的主语是"底栏这会儿该露什么"：`enterSyncWait()` / `leaveSyncWait()`（调用方在工作线程
 * 或嵌套事件循环里等待时，把「在等什么」写到底栏）、
 * `setDownloadUiBusy()`（全局忙态，挡住会打架的操作）、`updateBottomBar()` /
 * `updateBottomBarRunState()`（那一行与左下角那枚运行图标）、`updateDownloadProgressUi()` /
 * `onVersionDownloadStats()`（三根进度条）。分出来之后，"底栏为什么是这种颜色 / 这句话"
 * 只在一个文件里翻。
 *
 * 【唯一出处】
 *
 * 左下角那枚运行图标的三态与"正在启动优先"的规矩在 `RunStateMark`；任务那一段的摘要只有
 * `Tasks::collapsedSummary()`；取色只用底栏的调色板。
 *
 * 【判据不在这一层】
 *
 * 会话与下载的事实来自 `LauncherManager` / `GameSessionController` /
 * `DownloadTaskLedgerController`；这一层只把它们摆成底栏的样子。
 */

#include "MainWindow.hpp"

// Linux 移植：相邻头文件引用使用 Windows 路径分隔符，Linux 编译需改用正斜杠。
#include "../ui/Animations.hpp"
#include "../ui/MainWindowUI.hpp"
#include "../ui/SkinModel.hpp"
#include "auth/AuthManager.hpp"
#include "util/HomeGreeting.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/CrashReportController.hpp"
#include "controllers/DownloadCompletionController.hpp"
#include "controllers/DownloadTaskLedgerController.hpp"
#include "controllers/GameSessionController.hpp"
#include "controllers/InstallPageController.hpp"
#include "controllers/MainWindowViewData.hpp"
#include "controllers/ServerRunController.hpp"
#include "controllers/ServerWorkspaceController.hpp"
#include "launcher/LauncherManager.hpp"
#include "manage/VersionManager.hpp"
#include "server/ServerProcess.hpp"
#include "server/ServerRegistry.hpp"
#include "tasks/TaskSnapshot.hpp"

#include <QApplication>
#include <QEventLoop>
#include <QPixmap>
#include <QWidget>

using namespace MainWindowViewData;

void MainWindow::enterSyncWait(const QString &statusText) {
    // 调用方都在工作线程或嵌套事件循环里等（取清单、读版本 Java 要求、下载 Java、导出前换令牌），
    // UI 线程并不阻塞；这里只负责把「在等什么」写到底栏和任务中心，不套全程序忙指针。
    m_syncWaitStack.append(m_syncWaitStatus);
    m_syncWaitStatus = statusText;
    updateBottomBar();
    // 不刷这一次，上面那些改动要等进入等待循环并重新绘制时才看得见。
    // 排掉用户输入是**必须的**：不排的话这次 processEvents() 会把用户在这期间的点击
    // 送回来，触发重入。
    QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
}

void MainWindow::leaveSyncWait() {
    // 多出来的 leave 直接忽略：调用方未成对调用时，至少不越界弹栈。
    if (m_syncWaitStack.isEmpty()) {
        return;
    }
    m_syncWaitStatus = m_syncWaitStack.takeLast();
    updateBottomBar();
}

void MainWindow::setDownloadUiBusy(bool busy) {
    m_downloadInFlight = busy;
    // ---------- 这几项**故意不灰** ----------
    // 启动按钮、「已安装版本」下拉框、实例页那张树不能跟着 busy 一起灰：理由是
    // **"在下载"和"能启动什么"是两件事**，而且现在按版本分开了 ——
    // 正在装的那个从 launchable 里滤掉（见 installingVersionIds()），列表里剩下的
    // 都是文件齐的。所以"界面显示选的 A、实际在下的却是 B"这种误判在做完过滤之后
    // 不可能发生，而"装 1.20.1 的时候开一个早就装好的 1.18.2"是用户明确要的。
    //
    // 真正危险的那一种由 onStartButtonClicked() 里那道**按版本**的闸口兜住。
    //
    // 安装页那一整层（名称框、加载器、安装按钮、返回）和两颗「导入整合包…」**不再跟着灰**
    // （#355）：共享下载器忙时点下去会排进任务队列，参数在点击那一刻定死（见
    // `InstallPageController::installClicked()`、`ImportController::confirmLocalImport()`），
    // 之后再改名字、换加载器不会改动已排队或正在跑的那一件。
    // 实例页左边那列也一起灰：换游戏文件夹 = 换一整套 .minecraft，下载中途换过去
    // 会让这一批文件一半写进 A、一半写进 B。列表本体与「添加」的可用性一律由
    // updateFolderButtons() 一处说了算（它同时看这一位和长流程举的牌子），这里不再
    // 单独 setEnabled —— 两处各判一次，漏掉的那一处就是上面那种"半批在里面半批在外面"。
    // 「移除」的灰/亮仍由齿轮菜单自己按行算（见 FolderMenu 的 protectedFolder）。
    //
    // 「模组加载器」那棵树的样子全由 m_installPage->updateLoaderRows() 一处决定；「安装」
    // 那个按钮还要看名称合法不合法，走 m_installPage->updateInstallNameState() 一处。
    m_installPage->updateLoaderRows();
    m_installPage->updateInstallNameState();
    // 重灌一遍"能启动的实例"：上面那条过滤（在装的那个先不出现）要立刻生效 ——
    // 置忙那一刻它该从列表里消失，置闲那一刻它该回来（成功的话还在
    // `DownloadCompletionController::onFinished` 里被选中，那句也在这个函数之后跑）。
    refreshInstalledVersions();
    updateFolderButtons();

    // ---------- 底栏那一格那个数字：从这里起/到这里止只由账本说了算 ----------
    // 进度条和"已下载 d / t"那几样都在**任务自己身上**（`Tasks::TaskSnapshot`），
    // 这一格只是账本的一块投影 —— 要清的不是三个成员，而是"把这一批的那件任务收掉"。
    if (busy) {
        m_downloadTaskLedger->begin();
    } else {
        // 这一批到此为止（"为什么这是兜底、为什么不会把成功改写成失败"逐字在
        // `DownloadTaskLedgerController::finish()` 里）。
        m_downloadTaskLedger->finish(tr("本批下载未正常结束。"));
    }
    updateBottomBar();
}

void MainWindow::updateHomeGreeting() {
    // 名字和上面账号胶囊同一个判据：登录了（或是离线账号）才带名字。
    const bool signedIn = offlineIdentity() || m_authManager->loggedIn();
    const QString name = signedIn ? m_authManager->playerName().trimmed() : QString();
    m_ui->setHomeHeroTitle(HomeGreeting::text(QDateTime::currentDateTime(), m_greetingLastOpened,
                                              m_greetingHadInstances, name),
                           name);
}

void MainWindow::updateBottomBar() {
    // ---------- 左：头像 + 用户名 ----------
    // 登录过就是档案里的真名（登录那一刻拿到的，或者开窗时从盘上读回来的那份）；
    // 没登录是占位的 "Player" —— 这里不自己造假名字，也不去猜。
    const QString name = m_authManager->playerName();
    m_ui->getAccountLabel()->setText(name);
    // 名字下面那行：这次启动会用哪种身份。**判据只看一件事**（当前账号是不是离线账号），
    // 不自己推"应该用哪个" —— 真正的判据在 onStartButtonClicked() 里，两处一旦各写一套
    // 就会出现"底栏说正版、启动时却说请先登录"。现在两处读的是**同一个函数**
    // （offlineIdentity()），连"各写一套"的可能都没有了。
    // NOTE: loggedIn() 是"盘上有账户"的意思（AuthManager::loggedIn() = uuid 非空），
    // 令牌过期了它照样是 true —— 那没关系：这一行说的是**身份**，令牌过没过期是
    // 启动那一刻刷新才知道的事（那时失败会有弹窗说清原因）。
    const QString accountType =
        offlineIdentity()
            ? MainWindowUI::accountTypeOfflineText()
            : (m_authManager->loggedIn() ? MainWindowUI::accountTypeOnlineText()
                                         : MainWindowUI::accountTypeNotLoggedInText());
    m_ui->getAccountTypeLabel()->setText(accountType);
    // 主页右上那颗头像是账号的唯一可见入口；底栏那份标签只为兼容保留数据。
    // 名字和账号类型写在头像的悬停提示里；没登录（也不是离线账号）提示「登录」、头像画占位（pixmap 留空）。
    const bool signedIn = offlineIdentity() || m_authManager->loggedIn();
    if (QPushButton *entry = m_ui->getAccountSkinButton()) {
        // 第三方认证账号不能写成「微软账号」：那两个字在用户那里就是"正版"的意思。
        const QString type =
            offlineIdentity()
                ? MainWindowUI::accountTypeOfflineText()
                : (m_authManager->accountKind() == AuthManager::AccountKind::Authlib
                       ? MainWindowUI::homeAccountAuthlibText()
                       : MainWindowUI::homeAccountMicrosoftText());
        entry->setToolTip(signedIn ? name + QLatin1Char('\n') + type : MainWindowUI::homeAccountSignInText());
        entry->setAccessibleDescription(entry->toolTip());
    }
    updateHomeGreeting();
    // 头像优先用**真皮肤**抠出来的那一块（m_avatarPixmap，在 applyPlayerSkin() 里算好
    // 存着 —— 这里每次进度刷新都会被调到，不能现算）。没有它的时候（未登录、还没取到、
    // 取不到、贴图载不进来）退回首字母方块：退路必须留着，一块空白的头像比一个首字母
    // 更像"界面坏了"。
    // NOTE: setPixmap()/setText() 都会把另一份内容清掉（QLabel 只显示最后设的那一个），
    // 所以这里不用自己清。
    if (m_avatarPixmap.isNull()) {
        m_ui->getAvatarLabel()->setText(name.isEmpty() ? QStringLiteral("?")
                                                       : name.left(1).toUpper());
    } else {
        m_ui->getAvatarLabel()->setPixmap(m_avatarPixmap);
    }
    if (QLabel *avatar = m_ui->getHomeAvatarLabel()) {
        if (!signedIn) {
            avatar->setPixmap(QPixmap());
        } else if (m_avatarPixmap.isNull()) {
            avatar->setPixmap(QPixmap::fromImage(
                SkinModel::headAvatar(SkinModel::defaultSteveSkin(), avatar->width())));
        } else {
            avatar->setPixmap(m_avatarPixmap.scaled(avatar->size(), Qt::KeepAspectRatio,
                                                    Qt::FastTransformation));
        }
    }

    // ---------- 中：任务摘要 ----------
    // 这一格的内容**不在这里算**：显示谁是 `Tasks::collapsedSummary()` 那条纯规则的事，
    // 画成什么样是 `MainWindowUI::setBottomBarTaskSummary()` 的事。这里只负责"状态变了，
    // 重画一遍"。
    //
    // NOTE: 这一格**不能**写成三支抢优先级（启动 / 下载 / 同步等待）。要的是
    // "启动不再抢走并覆盖下载"：那两件事现在是账本里并列的两行，收起态挑一行展示而已，
    // 没有"借走"这回事，也就没有"借完要照原样还回去"。同步等待是唯一还压在上面的一层，
    // 理由写在 updateBottomBarTaskSummary() 里。
    updateBottomBarTaskSummary();

    // ---------- 右：当前实例运行状态 ----------
    // 进程状态独立于任务进度，整页刷新和会话变化时才需要更新。
    updateBottomBarRunState();
}

QList<RunningProcesses::Entry> MainWindow::runningProcessEntries() const {
    const QList<LauncherManager::GameSession> games = m_launcherManager->runningGames();
    QStringList runningServers =
        m_serverWorkspace != nullptr ? m_serverWorkspace->runningServerIds() : QStringList();
    if (m_serverWorkspace) runningServers.append(m_serverWorkspace->externalServerIds());
    QList<RunningProcesses::Entry> entries;
    entries.reserve(games.size() + runningServers.size());
    for (const LauncherManager::GameSession &game : games) {
        RunningProcesses::Entry entry;
        entry.kind = RunningProcesses::Entry::Kind::Client;
        entry.key = QString::number(game.sessionId);
        entry.startedAtMs = game.startedAtMs;
        entry.sessionId = game.sessionId;
        entry.versionId = game.versionId;
        entry.displayName = game.displayName.isEmpty() ? instanceDisplayName(game.versionId) : game.displayName;
        entry.accountName = game.accountName;
        entry.adopted = game.adopted;
        entry.instanceNumber =
            RunningProcesses::displayedInstanceNumber(game.instanceNumber, game.instanceNumbered);
        entries.append(entry);
    }
    for (const QString &serverId : runningServers) {
        const ServerRegistry::Entry desc = ServerRegistry::describe(serverId);
        RunningProcesses::Entry entry;
        entry.kind = RunningProcesses::Entry::Kind::Server;
        entry.key = RunningProcesses::makeServerKey(serverId);
        entry.serverExternal = m_serverWorkspace->isExternalRunning(serverId);
        const auto *process = entry.serverExternal ? nullptr : m_serverWorkspace->process(serverId);
        const qint64 startedAtMs = process ? process->startedAtMs() : 0;
        entry.adopted = process && process->wasReattached();
        entry.startedAtMs = process && startedAtMs <= 0 && !entry.adopted && m_serverRun
            ? m_serverRun->startedAtMs(serverId) : startedAtMs;
        entry.serverConnecting = process && process->isConnecting();
        entry.serverStarting = process && process->status() == ServerModel::Status::Starting;
        entry.serverNativeConsole = process && process->usesNativeConsole();
        entry.serverId = serverId;
        entry.displayName = desc.name.isEmpty() ? serverId : desc.name;
        entry.serverFlavor = desc.flavor;
        entry.serverStopping =
            process != nullptr && process->status() == ServerModel::Status::Stopping;
        entry.serverForceKillAllowed = process != nullptr && process->forceKillAllowed();
        entries.append(entry);
    }
    RunningProcesses::sortNewestFirst(entries);
    return entries;
}

/// 底栏左下那一格（运行状态）整个重画一遍 —— 运行图标的颜色、第一行、第二行。
/// 只显示两种状态：「未运行」（灰）与「%1 个进程运行中」（绿，客户端与服务端合计）；
/// 启动与崩溃提示交由任务中心处理。
void MainWindow::updateBottomBarRunState() {
    QLabel *runStateLabel = m_ui->getRunStateLabel();
    QLabel *runStateDetailLabel = m_ui->getRunStateDetailLabel();
    QLabel *runStateMarkLabel = m_ui->getRunStateMarkLabel();
    const QList<RunningProcesses::Entry> entries = runningProcessEntries();
    // 主页启动区主按钮始终保持「启动游戏」（即使当前实例在跑也可再次启动多开）；这里仍取当前选中实例 ID 给详情显示用。
    const QString currentId = selectedVersionId(m_ui->getInstalledVersionCombo());

    const int totalCount = RunningProcesses::totalCount(entries);
    const bool anyRunning = totalCount > 0;
    const MainWindowUI::RunStateMark mark =
        anyRunning ? MainWindowUI::RunStateMark::Running : MainWindowUI::RunStateMark::Idle;
    runStateMarkLabel->setPixmap(
        MainWindowUI::runStateMarkPixmap(mark, m_ui->getBottomBar()->palette()));
    runStateMarkLabel->setVisible(true);

    // 左下那一格现在点不点得开 = 运行进程面板里有没有进程（客户端或服务端任一在跑即可展开）。
    m_ui->setRunPanelAvailable(anyRunning);
    // 图标轨里这一格只画图标和进程数；数和下面那句「%1 个进程运行中」是同一份。
    m_ui->setRunStateCount(totalCount);

    if (!anyRunning) {
        runStateLabel->setText(MainWindowUI::runStateNotRunningText());
        runStateLabel->setVisible(true);
        runStateDetailLabel->setText(QString());
        runStateDetailLabel->setVisible(false);
        return;
    }

    runStateLabel->setText(MainWindowUI::runStateRunningCountText(totalCount));
    runStateLabel->setVisible(true);

    if (totalCount == 1 && entries.first().kind == RunningProcesses::Entry::Kind::Client) {
        const RunningProcesses::Entry &only = entries.first();
        const bool showDetail = MainWindowUI::runStateShowsDetail(
            m_ui->isHomeTabCurrent(), currentId, only.versionId, false);
        runStateDetailLabel->setVisible(showDetail);
        runStateDetailLabel->setText(
            showDetail
                ? RunningProcesses::numberedName(instanceDisplayName(only.versionId), only.instanceNumber)
                : QString());
        return;
    }

    int clientCount = 0;
    for (const RunningProcesses::Entry &entry : entries) {
        if (entry.kind == RunningProcesses::Entry::Kind::Client) {
            ++clientCount;
        }
    }
    QStringList lines;
    lines.reserve(entries.size());
    for (const RunningProcesses::Entry &entry : entries) {
        if (entry.kind == RunningProcesses::Entry::Kind::Client) {
            const QString name =
                RunningProcesses::numberedName(instanceDisplayName(entry.versionId), entry.instanceNumber);
            lines.append((clientCount > 1 && !entry.accountName.isEmpty())
                             ? MainWindowUI::runStateDetailWithAccount(name, entry.accountName)
                             : name);
        } else {
            lines.append(entry.displayName);
        }
    }
    runStateDetailLabel->setVisible(!lines.isEmpty());
    runStateDetailLabel->setText(lines.join(QStringLiteral("、")));
}

// ---------- 任务中心（底栏那格的投影 + 任务动作） ----------
// 在 `src/MainWindowTasks.cpp`（同一个类，另一个翻译单元）。


// ---------- 脸上那张图（外观拉取 / 落盘 / 铺到窗口上） ----------
// 在 `src/MainWindowSkin.cpp`（同一个类，另一个翻译单元）。


QString MainWindow::instanceDisplayName(const QString &versionId) const {
    // 用下拉框里那条文本，也就是用户看惯了的显示名（可能是"我的整合包-1.20.1-Forge"），
    // 而不是裸目录名。找不到（版本刚被删、或者压根不在本地）时退回版本号本身 ——
    // 底栏宁可显示一个用户没见过的目录名，也不能什么都不显示。
    const QComboBox *combo = m_ui->getInstalledVersionCombo();
    const int index = combo->findData(versionId);
    return index >= 0 ? combo->itemText(index) : versionId;
}

void MainWindow::updateDownloadProgressUi(int done, int total, int failed,
                                          const QString &currentFile) {
    // 这一批对上的那件任务（没有这一批 = 无效号）。**进度只往它身上写** —— 底栏那一格和
    // 任务中心面板都是从账本投影出来的，没有第二处要同步（账本是唯一真相）。
    const Tasks::TaskId task = m_downloadTaskLedger->task();

    // 下载计数已经到 100%（或这一批根本不需要网络下载）、只剩盘上已有文件的核对 /
    // 本机复用没结账时，那一格固定写「核验下载列表中」（#404）：再按文件名滚动的话，
    // 数字不动、文件名飞速滚，看起来像卡在下载里。判据只问下载器是不是真的只剩这一阶段。
    const DownloadManager *downloads = m_versionManager != nullptr ? m_versionManager->downloads() : nullptr;
    const bool verifying = downloads != nullptr && downloads->isVerifyingFilesOnly();

    // 标题下面那行小字。**没报过总数时只说"已下载多少"，不许编一个百分比出来**。
    // `total <= 0` 在这里是"这一批还没报过总数"（版本 json 还在路上、
    // 或者加载器安装器那类还算不出要下几个文件）——不是"这一批下了 0 个"。
    const int downloaded = qMax(0, done - failed);
    QString detail;
    if (verifying) {
        detail = tr("核验下载列表中");
    } else if (total <= 0) {
        detail = downloaded > 0 ? tr("已下载 %1 个文件").arg(downloaded) : tr("正在准备下载…");
    } else {
        // 计数单独占第一行：任务中心那一行只画 detail 的第一行，文件名跟在后面时
        // 宽一点的文件名会把“已下载 12 / 432 个文件”挤出去，用户只看见文件名在跳。
        detail = tr("已下载 %1 / %2 个文件").arg(downloaded).arg(total);
        if (failed > 0) {
            detail += tr("，失败 %1").arg(failed);
        }
        if (!currentFile.isEmpty()) {
            // 路径可能很长（asset 目录层级深），只显示文件名。
            detail += QLatin1Char('\n') + QFileInfo(currentFile).fileName();
        }
    }

    if (task != Tasks::invalidTaskId() && m_activityCenter->tasks()->has(task)) {
        // 文件总字节已知时按字节画进度，其余情况由账本按已处理文件数计算。
        const auto [bytesDone, bytesTotal] = downloads != nullptr
            ? downloads->batchByteProgress() : qMakePair<qint64, qint64>(0, -1);
        m_activityCenter->tasks()->setBatchTransfer(task, done, total, bytesDone, bytesTotal);
        // 手里一个数都没有的那一帧（下一批刚开头）不盖掉别人写的阶段说明；
        // 空的、或者是这里上次写的计数，照常换成「正在准备下载…」。
        // 核验阶段不看那几个数：总数可能是 0（全是已有文件），固定文案照常覆盖。
        const QString current = m_activityCenter->tasks()->snapshot(task).detail;
        if (verifying || total > 0 || downloaded > 0 || current.isEmpty() || current == m_lastDownloadDetail) {
            m_activityCenter->tasks()->setDetail(task, detail);
            m_lastDownloadDetail = detail;
        }
        // ⚠ 这一段里**不要**再自己写进度条和状态栏。它们由 `taskChanged` → 底栏重画那一发
        // 统一摆（`Anim::smoothProgress()` 也在那条路上）——两处各写一次，用户看到的是
        // 同一格在 240 ms 的追值动画里被第二只手按住，实际表现是"条子偶尔一顿"。
    }

    // 这里**不需要**"这一格现在不归下载就一个像素都不许动"那种闸：这一句只改
    // **任务自己的** detail，改不到底栏那一格的标题（那一格的标题由
    // `Tasks::collapsedSummary()` 现算，而"在同步等待"那一层压在它上面，见
    // updateBottomBarTaskSummary()）。"启动那几句话被 200 ms 一帧
    // 的下载顶掉"在结构上不可能发生。
}

void MainWindow::onVersionDownloadStats(int done, int total, int failed,
                                        const QString &currentFile) {
    // 前缘节流：200 ms 内的后续更新直接丢掉。不这么做的话，5000 多个 asset 会疯狂重排
    // 状态栏，界面反而卡住。
    // 最后一帧直接发布，保留该批的最终字节数与文件数。
    if (!m_downloadTaskLedger->takeProgressTick() && (total <= 0 || done < total)) {
        return;
    }
    updateDownloadProgressUi(done, total, failed, currentFile);
}
