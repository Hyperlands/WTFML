/**
 * @file MainWindowServer.cpp
 * @brief 服务端那两页的接线：列表重扫、点一行之后发生什么、控制台怎么开、设置页那几组动作、修 / 删 / 起停，以及「新建服务端」那一页。
 *
 * 【为什么单独一个翻译单元】
 *
 * 这一片的主语只有一样：`ServerRegistry` 里那几台服务端，以及
 * `ServerWorkspaceController` / `ServerRunController` / `ServerConsoleController` /
 * `ServerSettingsPageController` 给的那几格事实。它不碰实例树、下载批次、账号 ——
 * 从 `MainWindow.cpp` 分出来，改"点一行服务端之后发生什么"时不必在整扇窗里翻。
 *
 * 「新建服务端」那一页（`openNewServerPage()` / 三档那一串 / `installServer()`）也在这里：
 * 它和列表共用同一份 `ServerRegistry` 与 `ServerInstallController`，"装好之后回到列表"
 * 那条收尾本来就在这片的 `finishUpdateBatch()` 旁边。
 *
 * 文件顶上那个匿名命名空间也跟着搬：`loaderMarkIndexForServerFlavor()` 只给这一片算
 * 「服务端类型列挂哪张小图」，`kMaxLoggedServerLineChars` 只给这里截日志行 —— 留在原来的
 * 地方就是"一个只在别处用的常量"。内链接的东西不跨翻译单元，所以它必须整段跟着走。
 *
 * 【这一片里没有判据】
 *
 * 命令怎么拼、起来没有、宽限多久才允许强杀，在 `server/ServerRun.hpp`；
 * 装到哪一步、还差哪一份元数据，在 `download/ServerInstall.hpp` 与
 * `server/ServerInstallRun.hpp`；EULA 与那几份文件在 `server/ServerCheck.hpp`。
 * 这里只把"谁按了什么 → 调哪一个 / 界面上那颗按钮该写什么字"接起来。
 */

#include "server/ServerContent.hpp"
#include "server/ServerWriteGuard.hpp"
#include "util/FileRename.hpp"
#include "manage/FolderManager.hpp"
#include "ServerSettingsPage.hpp"
#include "manage/BackupFiles.hpp"
#include "MainWindow.hpp"
#include "InstanceFilesPage.hpp"
#include "controllers/InstanceUpdateCheckController.hpp"

#include "../ui/InlineMessage.hpp"
#include <QElapsedTimer>
#include "../ui/ListRowDelegate.hpp"
#include "../ui/LoadingState.hpp"
#include "../ui/VersionIcons.hpp"
#include "../ui/OverlayHost.hpp"
#include "../ui/Theme.hpp"
#include "controllers/DownloadQueueController.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/MainWindowViewData.hpp"
#include "controllers/ServerConsoleController.hpp"
#include "controllers/ServerManagementActions.hpp"
#include "controllers/ServerRunController.hpp"
#include "controllers/ServerSettingsPageController.hpp"
#include "controllers/ServerVersionPicker.hpp"
#include "controllers/ServerWorkspaceController.hpp"
#include "download/DownloadManager.hpp"
#include "download/FabricApi.hpp"
#include "download/ServerInstall.hpp"
#include "server/ServerVersionProbe.hpp"
#include "server/ServerInstallRun.hpp"
#include "server/ServerModel.hpp"
#include "server/ServerProcess.hpp"
#include "server/ServerRegistry.hpp"
#include "manage/VersionManager.hpp"
#include "manage/InstanceFilter.hpp"
#include "server/ServerRun.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "util/AppPaths.hpp"
#include "util/SystemMemory.hpp"
#include "util/ZipUtil.hpp"
#include "TextMarks.hpp"

#include <QDesktopServices>
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QLayout>
#include <QLineEdit>
#include <QNetworkAccessManager>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QUrl>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>
#include <memory>

using namespace MainWindowViewData;

namespace {

/// 服务端那一档在 `VersionIcons::loaderMark()` 那张表里的下标。
///
/// 那张表的顺序是 0 Fabric / 1 Forge / 2 NeoForge / 3 OptiFine / 4 Quilt，5（「不安装（纯原版）」）
/// 和越界的下标给草方块。服务端八档里 Fabric / Forge / NeoForge / Quilt 有自己那张图，
/// 其余（原版 / Paper / Purpur / Spigot）一律拿草方块 —— 别去新画一张，也别借 OptiFine 的。
int loaderMarkIndexForServerFlavor(ServerInstall::Flavor flavor) {
    switch (flavor) {
    case ServerInstall::Flavor::Fabric:
        return 0;
    case ServerInstall::Flavor::Forge:
        return 1;
    case ServerInstall::Flavor::NeoForge:
        return 2;
    case ServerInstall::Flavor::Quilt:
        return 4;
    default:
        return 5;
    }
}

/// 启动器日志里一行最多留这么多个字符。服务端那些行可以很长（mod 列表、堆栈），
/// 原样抄进去的话底栏那个日志窗会被一条长句撑得没法看。**只截写进日志的这一份**，
/// 控制台那一页里照旧是原话。
constexpr int kMaxLoggedServerLineChars = 400;

enum { kServerTypeRole = Qt::UserRole + 0x5352, kServerRunningRole, kServerSearchRole };
using ServerFilterButton = MainWindowUI::ServerFilterButton;

ServerFilterButton filterTypeForFlavor(ServerInstall::Flavor flavor) {
    switch (flavor) {
    case ServerInstall::Flavor::Paper:
    case ServerInstall::Flavor::Purpur:
    case ServerInstall::Flavor::Spigot:
        return ServerFilterButton::Plugins;
    case ServerInstall::Flavor::Fabric:
    case ServerInstall::Flavor::Forge:
    case ServerInstall::Flavor::NeoForge:
    case ServerInstall::Flavor::Quilt:
        return ServerFilterButton::Mods;
    case ServerInstall::Flavor::Vanilla:
        return ServerFilterButton::Vanilla;
    }
    return ServerFilterButton::Vanilla;
}

void fillServerRow(QTreeWidgetItem *item, const ServerRegistry::Entry &entry,
                   const ServerRun::ServerProcess *process, bool starting, bool external) {
    const auto processStatus = process ? process->status()
        : (entry.installed ? ServerModel::Status::Ready : ServerModel::Status::NotInstalled);
    const auto status = starting && processStatus != ServerModel::Status::Stopping
        ? ServerModel::Status::Starting : processStatus;
    const bool running = process && process->isRunning();
    const QString flavor = ServerInstall::flavorName(entry.flavor);
    const QString loaderVersion = entry.loaderVersion.trimmed();
    const QString version = loaderVersion.isEmpty() ? entry.gameVersion : loaderVersion;
    QString typeAndVersion = (flavor + QLatin1Char(' ') + version).trimmed();
    if (!entry.buildId.isEmpty()) typeAndVersion += QStringLiteral(" #%1").arg(entry.buildId);
    item->setData(0, kServerTypeRole, static_cast<int>(filterTypeForFlavor(entry.flavor)));
    item->setData(0, kServerRunningRole, external || running || status == ServerModel::Status::Starting);
    item->setData(0, kServerSearchRole,
                  QStringList{entry.name, entry.serverId, entry.gameVersion, loaderVersion, typeAndVersion});

    // 类型和端版本放在中间一列。左侧补充状态及不同于端版本的游戏版本。
    QStringList facts;
    if (!entry.gameVersion.isEmpty() && entry.gameVersion != version) {
        facts << MainWindow::tr("Minecraft %1").arg(entry.gameVersion);
    }
    facts << (external ? MainWindow::tr("外部运行") : ServerModel::statusName(status));
    item->setText(0, entry.name);
    item->setData(0, ListRowDelegate::SubtitleRole, facts.join(QStringLiteral(" · ")));
    item->setData(0, ListRowDelegate::MetaRole, typeAndVersion);
    item->setData(0, ListRowDelegate::MetaIconRole,
                  QIcon(VersionIcons::loaderMark(loaderMarkIndexForServerFlavor(entry.flavor), 32)));
    QStringList tip{typeAndVersion};
    if (!entry.note.isEmpty()) tip << entry.note;
    tip << QDir::toNativeSeparators(entry.dirPath);
    item->setToolTip(0, tip.join(QLatin1Char('\n')));

    ListRowDelegate::LaunchKind kind = ListRowDelegate::LaunchKind::Start;
    QString text = MainWindowUI::serverStartText();
    QString launchTip = MainWindow::tr("启动服务端");
    if (external) {
        kind = ListRowDelegate::LaunchKind::Busy;
        text = MainWindow::tr("外部运行");
        launchTip = MainWindow::tr("此服务端由外部程序运行，请先在原控制台停服。");
    } else if (process && process->isManaged() && !running && !process->isConnecting()) {
        // Java 已停，托管进程还未交还目录。收到退出帧后 onExited 会恢复启动按钮。
        kind = ListRowDelegate::LaunchKind::Busy;
        text = MainWindowUI::serverStoppingText();
        launchTip = text;
    } else if (status == ServerModel::Status::Starting) {
        kind = ListRowDelegate::LaunchKind::Busy;
        text = ServerModel::statusName(status);
        launchTip = text;
    } else if (!entry.launchJarProblem.isEmpty()) {
        kind = ListRowDelegate::LaunchKind::Repair;
        text = MainWindow::tr("查看详情");
        launchTip = entry.launchJarProblem;
    } else if (!entry.installed) {
        kind = ListRowDelegate::LaunchKind::Repair;
        text = MainWindowUI::serverRepairText();
        launchTip = MainWindow::tr("实例尚未安装完成。请点击「修复」下载缺失的文件。");
    } else if (running) {
        const bool stopping = status == ServerModel::Status::Stopping;
        kind = stopping ? ListRowDelegate::LaunchKind::Busy : ListRowDelegate::LaunchKind::Stop;
        text = stopping ? MainWindowUI::serverStoppingText() : MainWindowUI::serverStopText();
        launchTip = stopping ? MainWindow::tr("已发送停止请求，正在等待保存并退出")
                             : MainWindow::tr("保存后自行退出（推荐）");
    }
    item->setData(0, ListRowDelegate::LaunchKindRole, static_cast<int>(kind));
    item->setData(0, ListRowDelegate::LaunchTextRole, text);
    item->setData(0, ListRowDelegate::ActionTipRole,
                  QStringList{MainWindow::tr("打开服务端目录"), MainWindow::tr("更多操作"), launchTip});
}

}  // namespace

void MainWindow::refreshServerList() {
    if (m_ui == nullptr) {
        return;
    }
    QElapsedTimer timer;
    timer.start();
    QTreeWidget *tree = m_ui->getServerList();
    if (tree == nullptr) {
        return;
    }
    const QString keepId = [&tree] {
        const QTreeWidgetItem *current = tree->currentItem();
        return current == nullptr ? QString() : current->data(0, Qt::UserRole).toString();
    }();

    tree->clear();
    const QList<ServerRegistry::Entry> entries = ServerRegistry::scanAll();
    QStringList serverIds;
    for (const auto &entry : entries) serverIds.append(entry.serverId);
    m_serverWorkspace->restoreManaged(serverIds);
    const QSize rowSize(0, ListRowDelegate::rowHeight());
    QTreeWidgetItem *preferred = nullptr;
    for (const ServerRegistry::Entry &entry : entries) {
        auto *item = new QTreeWidgetItem(tree);
        item->setData(0, Qt::UserRole, entry.serverId);
        // 自定义 icon.png 优先；没有才按服务端 ID 分配稳定颜色——和实例封面同一套。
        QPixmap cover(entry.iconPath);
        if (cover.isNull()) cover = VersionIcons::isoBlock(VersionIcons::isoBlockKindFor(entry.serverId), 48);
        item->setData(0, ListRowDelegate::CoverRole, QIcon(cover));
        item->setSizeHint(0, rowSize);
        fillServerRow(item, entry, m_serverWorkspace->process(entry.serverId), m_serverRun->isStarting(entry.serverId),
                      m_serverWorkspace->isExternalRunning(entry.serverId));
        if (entry.serverId == keepId) preferred = item;
    }
    tree->setCurrentItem(preferred);
    applyServerListFilters();
    m_ui->setServerFolderText(tr("%1（%2 个服务端）")
                                  .arg(QDir::toNativeSeparators(ServerRegistry::rootDir()))
                                  .arg(entries.size()));
    if (timer.elapsed() >= 80) {
        qInfo().noquote() << QStringLiteral("refreshServerList: %1 ms for %2 servers")
            .arg(timer.elapsed()).arg(entries.size());
    }
}

void MainWindow::applyServerListFilters() {
    auto *tree = m_ui->getServerList();
    const auto tokens = InstanceFilter::searchTokens(m_ui->getServerSearchEdit()->text());
    const auto checked = [this](ServerFilterButton button) {
        return m_ui->getServerFilterButton(button)->isChecked();
    };
    int type = -1;
    for (const auto button : {ServerFilterButton::Vanilla, ServerFilterButton::Plugins, ServerFilterButton::Mods}) {
        if (checked(button)) type = static_cast<int>(button);
    }
    const bool runningOnly = checked(ServerFilterButton::Running);
    auto *current = tree->currentItem();
    QTreeWidgetItem *firstVisible = nullptr;
    for (int row = 0; row < tree->topLevelItemCount(); ++row) {
        auto *item = tree->topLevelItem(row);
        const auto searchFields = item->data(0, kServerSearchRole).toStringList();
        const bool matches = (type < 0 || item->data(0, kServerTypeRole).toInt() == type) &&
            (!runningOnly || item->data(0, kServerRunningRole).toBool()) &&
            std::all_of(tokens.cbegin(), tokens.cend(), [&](const QString &token) {
                return std::any_of(searchFields.cbegin(), searchFields.cend(), [&](const QString &field) {
                    return field.contains(token, Qt::CaseInsensitive);
                });
            });
        item->setHidden(!matches);
        if (matches && !firstVisible) firstVisible = item;
    }
    if (!current || current->isHidden()) tree->setCurrentItem(firstVisible);
    auto *empty = m_ui->getServerEmptyLabel();
    empty->setText(tree->topLevelItemCount() == 0 ? MainWindowUI::serverEmptyText()
                                                : MainWindowUI::serverNoMatchText());
    empty->setVisible(!firstVisible);
}

void MainWindow::openNewServerPage() {
    if (m_ui == nullptr) {
        return;
    }
    QWidget *formHost = m_ui->getServerFormHost();
    QStackedWidget *stack = m_ui->getServerStack();
    if (formHost == nullptr || stack == nullptr || formHost->layout() == nullptr) {
        return;
    }
    const bool fromDownload = sender() == m_ui->getDownloadNewServerButton();
    const QString selected = fromDownload
        ? m_ui->getDownloadNewServerButton()->property("selectedVersion").toString().trimmed()
        : QString();
    // 管理入口没有选过游戏版本，先回列表；不能借用主页实例的版本跳过这一步。
    if (selected.isEmpty()) {
        cancelPendingServerVersionProbe();
        m_ui->getTabWidget()->setCurrentIndex(MainWindowUI::downloadTabIndex());
        {
            const QScopedValueRollback<bool> suppress(m_suppressGameInstallServerJump, true);
            m_ui->getDownloadCategoryList()->setCurrentRow(MainWindowUI::downloadCategoryServerIndex());
        }
        stack->setCurrentIndex(MainWindowUI::downloadServerListIndex());
        return;
    }
    showNewServerForm(selected, fromDownload);
}

void MainWindow::showNewServerForm(const QString &selected, bool fromDownload) {
    if (m_ui == nullptr) {
        return;
    }
    QWidget *formHost = m_ui->getServerFormHost();
    QStackedWidget *stack = m_ui->getServerStack();
    if (formHost == nullptr || stack == nullptr || formHost->layout() == nullptr) {
        return;
    }
    cancelPendingServerVersionProbe();
    if (m_newServerPage == nullptr) {
        // 它**不是**单独开的一页：和「下载 → 游戏」那张安装页一样，就住在服务端那一栏的
        // 第二层里（产品要求"服务端下载和游戏下载一个样，不要搞独立的新界面"）。
        // 降成普通控件嵌进去之后，它的 accepted / rejected 只当"这一层该干什么"的通知。
        m_newServerPage = new NewServerPage(formHost);
        m_serverVersionPicker = new ServerVersionPicker(m_newServerPage, m_versionManager, m_resourceStore);
        m_newServerPage->setWindowFlags(Qt::Widget);
        m_newServerPage->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        formHost->layout()->addWidget(m_newServerPage);
        m_newServerPage->show();
        connect(m_newServerPage, &NewServerPage::fieldsChanged, this,
                [this] { updateNewServerSummary(m_newServerPage); });
        connect(m_newServerPage, &QDialog::accepted, this,
                &MainWindow::createServerFromNewServerPage);
        connect(m_newServerPage, &QDialog::rejected, this, &MainWindow::leaveNewServerPage);
    }
    // 摆那八档（**每次开页都重喂**：页面是复用的）。哪几档要填哪几格由这一层翻好
    // （`ServerInstall` 那一层知道，页面不知道）。
    QList<NewServerPage::FlavorOption> options;
    for (const ServerInstall::Flavor flavor : ServerInstall::allFlavors()) {
        NewServerPage::FlavorOption option;
        option.token = ServerInstall::flavorToken(flavor);
        option.name = ServerInstall::flavorName(flavor);
        option.note = ServerInstall::flavorNote(flavor);
        // 哪几档要哪几格 —— 和 `ServerInstall::planFor()` 里"缺它会 ok=false"的那几条一字对应。
        switch (flavor) {
        case ServerInstall::Flavor::Forge:
        case ServerInstall::Flavor::NeoForge:
            option.needsLoader = true;
            break;
        case ServerInstall::Flavor::Fabric:
            option.needsLoader = true;
            option.needsInstaller = true;
            option.offersFabricApi = true;
            break;
        case ServerInstall::Flavor::Quilt:
            option.needsInstaller = true;
            break;
        case ServerInstall::Flavor::Paper:
        case ServerInstall::Flavor::Purpur:
            option.needsBuild = true;
            break;
        default:
            break;
        }
        option.needsLoaderGame = true;
        options.append(option);
    }
    m_newServerPage->setFlavors(options, ServerInstall::flavorToken(ServerInstall::Flavor::Vanilla));
    // 这一趟是**新开的一页**：「Fabric API」那一行回到默认那一版，不留上一次选的「不安装」
    // （用户再切到 Fabric 时选择器会判重早退，那一行不会自己重摆）。
    if (m_serverVersionPicker != nullptr) m_serverVersionPicker->resetFabricApiForPageOpen();
    // 默认名与安装版本都来自刚选中的服务端版本。
    const QString currentVersion = selected;
    m_newServerPage->setDefaults(
        ServerRegistry::defaultServerName(ServerInstall::Flavor::Vanilla, currentVersion),
        currentVersion);
    const auto usage = SystemMemory::read();
    m_newServerPage->setMemoryDefaults(m_javaSettings->xmx(), m_javaSettings->autoMemory(),
        GlobalJavaSettings::suggestXmxMb(usage.totalMb, usage.totalMb > 0 ? usage.availableMb : -1),
        MainWindowUI::memoryCapForTotalMb(usage.totalMb));
    // 返回行右边那句（和游戏安装页「将基于原版 26.3 安装」同一格）：版本已经在列表里选好了。
    m_ui->setServerFormIntro(currentVersion.isEmpty()
                                 ? tr("将安装一个新服务端")
                                 : tr("将安装 %1 服务端").arg(currentVersion));
    if (auto *version = m_newServerPage->findChild<QLineEdit *>(MainWindowUI::newServerGameVersionEditName()))
        version->setReadOnly(fromDownload && !selected.isEmpty());
    if (auto *install = m_newServerPage->findChild<QPushButton *>(MainWindowUI::newServerCreateButtonName()))
        install->setText(fromDownload ? tr("安装") : tr("创建"));
    updateNewServerSummary(m_newServerPage);
    // accept()/reject() 会把这一页藏起来（`QDialog` 的老规矩）—— 再开一次要能露出来。
    m_newServerPage->show();
    // 走「下载 → 服务端」同一条路（和「游戏」下载一致）：切到下载页、翻到「服务端」那一栏、
    // 停在第二层那张安装表单上。不再开覆盖层 —— 用户要的就是"别搞独立的新界面"。
    if (QTabWidget *tabs = m_ui->getTabWidget()) {
        const int tab = MainWindowUI::downloadTabIndex();
        if (tab >= 0 && tab < tabs->count()) {
            tabs->setCurrentIndex(tab);
        }
    }
    if (QListWidget *categories = m_ui->getDownloadCategoryList()) {
        if (categories->currentRow() != MainWindowUI::downloadCategoryServerIndex()) {
            const QScopedValueRollback<bool> suppress(m_suppressGameInstallServerJump, true);
            categories->setCurrentRow(MainWindowUI::downloadCategoryServerIndex());
        }
    }
    stack->setCurrentIndex(MainWindowUI::downloadServerFormIndex());
    if (auto *name = m_newServerPage->findChild<QLineEdit *>(MainWindowUI::newServerNameEditName())) {
        name->setFocus();
        name->selectAll();
    }
}

void MainWindow::cancelPendingServerVersionProbe() {
    ++m_serverProbeGeneration;
    const bool wasProbing = m_serverProbeRequest != nullptr;
    delete m_serverProbeRequest.data();
    m_serverProbeRequest = nullptr;
    if (m_ui != nullptr && m_ui->getServerFormHost() != nullptr) {
        LoadingState::finish(m_ui->getServerFormHost());
    }
    if (wasProbing && m_ui != nullptr && m_ui->getServerStack() != nullptr &&
        m_ui->getServerStack()->currentIndex() == MainWindowUI::downloadServerFormIndex()) {
        m_ui->getServerStack()->setCurrentIndex(MainWindowUI::downloadServerListIndex());
    }
}

void MainWindow::fallbackToServerVersionList(const QString &title, const QString &message,
                                             bool isWarning) {
    cancelPendingServerVersionProbe();
    if (m_ui == nullptr) {
        return;
    }
    if (QTabWidget *tabs = m_ui->getTabWidget()) {
        const int tab = MainWindowUI::downloadTabIndex();
        if (tab >= 0 && tab < tabs->count()) {
            tabs->setCurrentIndex(tab);
        }
    }
    if (QListWidget *categories = m_ui->getDownloadCategoryList()) {
        if (categories->currentRow() != MainWindowUI::downloadCategoryServerIndex()) {
            const QScopedValueRollback<bool> suppress(m_suppressGameInstallServerJump, true);
            categories->setCurrentRow(MainWindowUI::downloadCategoryServerIndex());
        }
    }
    if (QStackedWidget *stack = m_ui->getServerStack()) {
        stack->setCurrentIndex(MainWindowUI::downloadServerListIndex());
    }
    if (m_newServerPage != nullptr) {
        m_newServerPage->show();
    }
    appendLog(message);
    if (m_ui->overlay() != nullptr) {
        if (isWarning) {
            InlineMessage::warning(m_ui->overlay(), title, message);
        } else {
            InlineMessage::information(m_ui->overlay(), title, message);
        }
    }
}

QJsonObject MainWindow::knownServerVersionJson(const QString &version, QString *manifestUrl) const {
    const QJsonObject local = m_versionManager->getVersionJson(version);
    if (ServerInstallRun::hasServerMetadata(local, version)) return local;

    if (const auto *downloads = m_versionManager->downloads()) {
        for (const auto &entry : downloads->getAvailableVersions()) {
            if (entry.id != version) continue;
            if (manifestUrl) *manifestUrl = entry.url;
            const auto cached = m_probedServerVersionJsons.constFind(version);
            if (cached != m_probedServerVersionJsons.cend() && cached->first == entry.url) {
                return cached->second;
            }
            break;
        }
    }
    return {};
}

void MainWindow::openServerPageForGameVersion(const QString &gameVersion) {
    if (m_ui == nullptr) {
        return;
    }
    const QString version = gameVersion.trimmed();
    QStackedWidget *stack = m_ui->getServerStack();
    QWidget *formHost = m_ui->getServerFormHost();
    if (version.isEmpty() || stack == nullptr || formHost == nullptr || formHost->layout() == nullptr) {
        return;
    }
    cancelPendingServerVersionProbe();

    // Already on the server form for this exact version: preserve user edits.
    if (m_newServerPage != nullptr &&
        stack->currentIndex() == MainWindowUI::downloadServerFormIndex() &&
        m_newServerPage->gameVersion() == version) {
        m_newServerPage->show();
        return;
    }

    MinecraftVersion selected;
    selected.id = version;
    const auto known = knownServerVersionJson(version, &selected.url);
    if (!known.isEmpty()) {
        if (ServerInstall::vanillaServerDownload(known).ok()) {
            showNewServerForm(version, true);
            return;
        }
        fallbackToServerVersionList(
            tr("暂无对应服务端"),
            tr("版本 %1 暂无对应的服务端，已返回服务端版本列表。").arg(version));
        return;
    }

    DownloadManager *downloads = m_versionManager->downloads();
    if (!downloads || selected.url.isEmpty()) {
        fallbackToServerVersionList(
            tr("无法确认服务端"),
            QCoreApplication::translate("ServerInstallController", "版本清单中无版本 %1。").arg(version),
            /*isWarning=*/true);
        return;
    }

    if (m_serverProbeNetwork == nullptr) {
        m_serverProbeNetwork = new QNetworkAccessManager(this);
    }
    const int generation = ++m_serverProbeGeneration;
    if (m_newServerPage != nullptr) {
        m_newServerPage->hide();
    }
    m_ui->setServerFormIntro(tr("将安装 %1 服务端").arg(version));
    stack->setCurrentIndex(MainWindowUI::downloadServerFormIndex());
    LoadingState::begin(formHost, tr("正在检查 %1 服务端…").arg(version));

    m_serverProbeRequest = new ServerInstallRun::ServerVersionProbe(
        this, m_serverProbeNetwork, selected, downloads->serverVersionJsonUrls(selected),
        [this, version, url = selected.url, generation](const QJsonDocument &doc, const QString &error) {
            if (generation != m_serverProbeGeneration) return;
            m_serverProbeRequest = nullptr;
            if (!error.isEmpty()) {
                fallbackToServerVersionList(
                    tr("无法确认服务端"),
                    tr("未能获取 %1 的版本信息：%2").arg(version, error),
                    /*isWarning=*/true);
                return;
            }
            const QJsonObject obj = doc.object();
            m_probedServerVersionJsons.insert(version, {url, obj});
            if (!ServerInstall::vanillaServerDownload(obj).ok()) {
                fallbackToServerVersionList(
                    tr("暂无对应服务端"),
                    tr("版本 %1 暂无对应的服务端，已返回服务端版本列表。").arg(version));
                return;
            }
            LoadingState::finish(m_ui->getServerFormHost());
            showNewServerForm(version, true);
        }, HttpClient::kDefaultTimeoutMs, [this, version, generation] {
            if (generation == m_serverProbeGeneration) {
                LoadingState::begin(m_ui->getServerFormHost(), tr("正在通过备用源检查 %1 服务端…").arg(version));
            }
        });
}

void MainWindow::createServerFromNewServerPage() {
    if (m_ui == nullptr || m_newServerPage == nullptr) {
        return;
    }
    // 「创建」真按下去了 —— 建这个服务端：名字洗成目录名、重名加后缀、写 `.wtfml-server`。
    const QString desired = ServerRegistry::sanitizeId(m_newServerPage->serverName());
    if (desired.isEmpty()) {
        // 话说完就停在表单上：刚填的东西不能因为一句提醒就没收。
        InlineMessage::warning(m_ui->overlay(), tr("此名称不能用作目录名"),
                               tr("请更换名称后重试（名称不能仅含标点或空白）。"));
        return;
    }
    const QString serverId = ServerRegistry::uniqueServerId(desired);
    ServerModel::Info info;
    info.name = m_newServerPage->serverName();
    ServerInstall::Flavor flavor = ServerInstall::Flavor::Vanilla;
    if (ServerInstall::flavorFromToken(m_newServerPage->flavorToken(), &flavor)) {
        info.flavor = flavor;
        info.flavorKnown = true;
    }
    info.gameVersion = m_newServerPage->gameVersion();
    info.loaderVersion = m_newServerPage->loaderVersion();
    info.installerVersion = m_newServerPage->installerVersion();
    info.buildId = m_newServerPage->buildId();
    info.memoryMb = m_newServerPage->memoryMb();
    info.autoMemory = m_newServerPage->autoMemory();
    info.followGlobalMemory = !info.autoMemory && info.memoryMb <= 0;
    // 「Fabric API」那一行（#167），判法和安装页那一行同一套：列表没回来先问一句；
    // 选了一版就随这一趟一起下进 mods/，并记进这个服务端的记录（「修复」时照它补上）。
    QList<VersionManager::ResourceFile> instanceFiles;
    QString fabricApiLog;  // 建成之后再写：建不成时日志不该先说「要装」
    if (info.flavorKnown && info.flavor == ServerInstall::Flavor::Fabric && m_serverVersionPicker != nullptr &&
        !m_newServerPage->fabricApiDeclined()) {
        if (m_serverVersionPicker->fabricApiState() == ServerVersionPicker::FabricApiState::Fetching) {
            if (!InlineMessage::question(m_ui->overlay(), MainWindowUI::fabricApiPendingTitle(),
                                         MainWindowUI::fabricApiPendingText(),
                                         MainWindowUI::fabricApiPendingSkipText(), tr("取消"), true)) {
                return;
            }
        } else if (const ResourceCatalog::VersionEntry *choice = m_serverVersionPicker->fabricApiChoice()) {
            VersionManager::ResourceFile file;
            QString why;
            if (!FabricApi::toInstanceFile(*choice, ServerRegistry::workingDirectory(serverId), &file, &why)) {
                InlineMessage::warning(m_ui->overlay(), tr("无法安装 Fabric API"), why);
                return;
            }
            instanceFiles.append(file);
            fabricApiLog = tr("将同时安装 Fabric API %1。").arg(FabricApi::displayVersion(choice->versionNumber));
        }
    }
    info.instanceFiles = VersionManager::instanceFilesToJson(instanceFiles);
    QString problem;
    if (!ServerRegistry::createServer(serverId, info, &problem)) {
        InlineMessage::critical(m_ui->overlay(), tr("无法创建此服务端"), problem);
        return;
    }
    if (!fabricApiLog.isEmpty()) appendLog(fabricApiLog);
    // 建好了：表单那一层退回去（下次进来从版本列表开始），并切到「管理 → 服务端」——
    // 用户刚建的那一行就在那儿。
    leaveNewServerPage();
    setInstanceMode(MainWindowUI::InstanceMode::Server);
    if (QTabWidget *tabs = m_ui->getTabWidget()) {
        const int tab = MainWindowUI::instancesTabIndex();
        if (tab >= 0 && tab < tabs->count()) {
            tabs->setCurrentIndex(tab);
        }
    }
    // 「创建」= 建目录 + 记一份账 + **当趟就把东西下下来 / 跑安装器**（不是"建完让
    // 用户自己再点一下安装"）。排在切页之后：那一行先以「未安装」露出来，
    // 紧接着任务中心就动起来 —— 用户看到的是"这一行正在变成能用的"。
    ServerInstall::Request request;
    request.flavor = info.flavor;
    request.gameVersion = info.gameVersion;
    request.loaderVersion = info.loaderVersion;
    request.installerVersion = info.installerVersion;
    request.buildId = info.buildId;
    installServer(serverId, request, instanceFiles);
}

void MainWindow::leaveNewServerPage() {
    cancelPendingServerVersionProbe();
    if (m_ui == nullptr) {
        return;
    }
    if (QStackedWidget *stack = m_ui->getServerStack()) {
        stack->setCurrentIndex(MainWindowUI::downloadServerListIndex());
    }
    // `accept()` / `reject()` 会把这一页藏起来；它就住在那层里，下次进来要还看得见。
    if (m_newServerPage != nullptr) {
        m_newServerPage->show();
    }
}

Tasks::TaskId MainWindow::installServer(const QString &serverId, const ServerInstall::Request &request,
                               QList<VersionManager::ResourceFile> instanceFiles,
                               const QString *approvedJava, std::function<bool()> targetStillReserved) {
    if (m_serverInstall == nullptr || serverId.isEmpty()) {
        return Tasks::invalidTaskId();
    }
    // 下载那一层只有一份批次状态，同时开两批会让两边的收尾互相算错 —— 所以忙的时候
    // 排进共享下载器队列（#355），排到它时共享下载器必然空闲（`sharedDownloaderIdle()`）。
    // 这一档这一轮接没接。**判据的唯一出处是 `ServerInstallRun::flavorSupported()`** ——
    // 页面上那颗「创建」的禁用读的也是它（Spigot：列出但明说暂不支持）。
    if (!ServerInstallRun::flavorSupported(request.flavor)) {
        InlineMessage::warning(m_ui->overlay(), tr("暂不支持此选项"),
                               ServerInstallRun::unsupportedReason(request.flavor));
        return Tasks::invalidTaskId();
    }
    const ServerInstall::Plan plan = ServerInstall::planFor(request);
    if (!plan.ok) {
        // `planFor()` 给的 `problem` 就是给用户看的那句话（那一层承诺过），别再另编一句。
        InlineMessage::critical(m_ui->overlay(), tr("无法安装此服务端"), plan.problem);
        return Tasks::invalidTaskId();
    }
    // 跑安装器的那三档（Forge / NeoForge / Quilt）才要 java。**在记账之前**问：
    // 问不到就什么都没排（不往任务中心里塞一项注定会失败的活）。
    const QString initialRoot = AppPaths::minecraftDir();
    QString java = approvedJava ? *approvedJava : QString();
    if ((!approvedJava && !pickServerInstallerJava(request, &java, serverId)) ||
        QDir(initialRoot) != QDir(AppPaths::minecraftDir())) {
        return Tasks::invalidTaskId();
    }
    // 「修复」一个已经有 Fabric API 的服务端：不再下第二份（两份会让服务端因重复模组起不来），
    // 也不替用户换版本。
    if (!instanceFiles.isEmpty() && FabricApi::installedIn(ServerRegistry::workingDirectory(serverId) + QStringLiteral("/mods"))) {
        appendLog(tr("实例中已有 Fabric API，未重复安装。"));
        instanceFiles.clear();
    }

    const QStringList names = ServerInstallRun::stepNames(request, plan);
    DownloadQueueController::Job job;
    job.kind = Tasks::TaskKind::Install;
    job.title = tr("安装服务端 %1").arg(serverId);
    job.target = serverId;
    job.steps = taskStepsFromNames(names, -1);
    job.reservedLabel = job.title;  // 同一个服务端只排一趟
    const QString gameRoot = AppPaths::minecraftDir();
    const int stepCount = static_cast<int>(names.size());
    job.start = [this, serverId, request, java, gameRoot, stepCount, instanceFiles, targetStillReserved](Tasks::TaskId id) {
        if (targetStillReserved && !targetStillReserved()) {
            finishTask(id, false, tr("目标目录已变化，已取消安装。"));
            return;
        }
        // 开始时只静默复核（#160）：游戏目录换了就记失败，不弹框。
        if (QDir(AppPaths::minecraftDir()) != QDir(gameRoot)) {
            const QString reason = tr("游戏目录已切换，未开始安装服务端。");
            appendLog(reason);
            finishTask(id, false, reason);
            return;
        }
        if (m_serverWorkspace->runningServerIds().contains(serverId) || ServerRegistry::worldLockedExternally(serverId)) {
            finishTask(id, false, tr("请先停止服务端，再修复启动文件。"));
            return;
        }
        m_serverInstallTaskId = id;
        m_serverInstallStepCount = stepCount;
        m_activityCenter->tasks()->setStepState(id, 0, Tasks::TaskStepState::Running);
        // NOTE: 百分比按"走到第几格"算（`stepsChanged` / `stepChanged` 那两条连线里往前推）。
        // 服务端安装的总量（一共要下多少字节）要等元数据取回来才知道，在那之前报任何
        // 百分数都是编的 —— 同 `Tasks::percentOf()` 那条"测不出就不显示"的规矩。
        m_activityCenter->tasks()->setProgress(id, 0, qMax(1, stepCount));
        m_serverInstall->start(request, serverId, java, nullptr, instanceFiles);
    };
    QString problem;
    bool waiting = false;
    const auto task = m_downloadQueue->enqueue(std::move(job), &problem, &waiting);
    if (task == Tasks::invalidTaskId()) {
        InlineMessage::information(m_ui->overlay(), tr("无法加入任务队列"), problem);
        return Tasks::invalidTaskId();
    }
    showStartNotice((waiting ? tr("服务端「%1」已加入队列，轮到后开始安装。")
                             : tr("已开始安装服务端「%1」，可在任务中心查看进度。"))
                        .arg(serverId));
    // 起手先切到服务端那一页：用户刚点的就是那儿，而"装到哪个实例里"这件事在这一页上
    // （任务中心那一条也带 targetId，点「打开目标位置」就是它的目录）。
    setInstanceMode(MainWindowUI::InstanceMode::Server);
    return task;
}

int MainWindow::serverJavaMajor(const QString &gameVersion) {
    if (gameVersion.isEmpty()) return 0;
    QJsonObject version = m_versionManager->getVersionJson(gameVersion);
    if (version.isEmpty()) {
        QEventLoop loop;
        bool completed = false;
        enterSyncWait(tr("正在读取 Minecraft %1 的 Java 要求…").arg(gameVersion));
        QTimer::singleShot(12000, &loop, &QEventLoop::quit);
        m_versionManager->inspectVersionDetails(gameVersion, &loop, [&](const QJsonObject &json) {
            version = json;
            completed = true;
            loop.quit();
        });
        if (!completed) loop.exec();
        leaveSyncWait();
    }
    if (version.isEmpty()) {
        // 没网 / 本地没有这份版本 json：退回 Mojang 官方对照表（唯一出处见
        // GlobalJavaSettings::javaMajorForGameVersion）。表里查不到才返回 0。
        const int fallback = GlobalJavaSettings::javaMajorForGameVersion(gameVersion);
        if (fallback > 0) {
            appendLog(tr("无法读取 Minecraft %1 的版本信息，已按官方对照表使用 Java %2。")
                          .arg(gameVersion)
                          .arg(fallback));
        }
        return fallback;
    }
    const int major = version.value(QStringLiteral("javaVersion")).toObject()
        .value(QStringLiteral("majorVersion")).toInt(8);
    return major >= 8 && major <= 100 ? major : 0;
}

bool MainWindow::pickServerInstallerJava(const ServerInstall::Request &request, QString *out,
                                         const QString &serverId) {
    if (out == nullptr) {
        return false;
    }
    out->clear();
    // 这一档跑不跑安装器 —— 判据是计划里有没有给工具参数（`installerJarName()` 的唯一出处
    // 就在那一层，这里不按"是哪一档"另判一遍）。
    const ServerInstall::Plan plan = ServerInstall::planFor(request);
    if (!plan.ok || ServerInstallRun::installerJarName(plan).isEmpty()) {
        return true;  // 不跑安装器 ⇒ 用不上 java（下下来就是服务端）
    }
    // 在版本查询的事件循环前固定目标，修复或创建升级副本时尊重原服务端的 Java 选择。
    const auto info = serverId.isEmpty() ? ServerModel::Info{} : ServerRegistry::readMeta(serverId);
    const int requiredJavaMajor = serverJavaMajor(request.gameVersion);
    const QString configuredJava = info.configuredJavaPath(m_javaSettings->javaPath());
    QString java;
    QString reason;
    const bool automatic = info.usesAutomaticJava(m_javaSettings->autoSelectJava());
    if (automatic && requiredJavaMajor == 0) {
        reason = tr("无法读取 Minecraft %1 的 Java 要求。请检查网络，或在「Java 管理」中手动指定 Java。")
            .arg(request.gameVersion);
    } else {
        m_javaSettings->serverJavaFor(requiredJavaMajor, configuredJava, automatic, &java, &reason);
    }
    if (java.isEmpty()) {
        appendLog(tr("无法获取安装此服务端所需的 Java：%1").arg(reason));
        InlineMessage::warning(m_ui->overlay(), tr("无法选择服务端 Java"), reason);
        return false;
    }
    if (java != configuredJava) {
        appendLog(tr("此版本需要 Java %1，安装时将改用 %2").arg(requiredJavaMajor).arg(java));
    }
    *out = java;
    return true;
}

// ======================================================================
// 服务端的「跑起来 / 停下来 / 控制台」（操作、停止时序）
// ======================================================================
//
// 这一片里**没有一条判据**：那条命令怎么拼、起来没有、退了算哪一档状态、宽限多久才允许
// 强杀，全在 `ServerRun.hpp`（纯头，verify 的 ZZ 一节钉死）；进程本身在 `ServerProcess`
// （mw_check 的 T41 拿本工程自己的 exe 当"服务端"跑整趟）。这一片是**接线** ——
// "谁在什么时候按了什么 → 调哪一个"，以及"界面上那颗按钮现在该写什么字"。

void MainWindow::activateServerRow(const QString &serverId) {
    if (serverId.isEmpty() || m_serverRun->isStarting(serverId)) {
        return;
    }
    const ServerRegistry::Entry entry = ServerRegistry::describe(serverId);
    if (!entry.installed) {
        if (!entry.launchJarProblem.isEmpty()) {
            InlineMessage::warning(m_ui->overlay(), tr("服务端暂时无法启动"), entry.launchJarProblem);
            return;
        }
        repairServer(serverId);  // 未装好 ⇒ 第三格就是「修复」
        return;
    }
    const ServerRun::ServerProcess *process = m_serverWorkspace->process(serverId);
    if (process != nullptr && ((process->isManaged() && !process->isRunning()) ||
                               process->status() == ServerModel::Status::Stopping ||
                               process->status() == ServerModel::Status::Starting)) {
        return;  // 停止中：第三格是灰的，等它自己退干净
    }
    if (process != nullptr && process->isRunning()) {
        m_serverRun->stop(serverId);
        return;
    }
    m_serverRun->start(serverId);
}

void MainWindow::openServerConsole(const QString &serverId) {
    if (m_serverWorkspace->isExternalRunning(serverId)) {
        InlineMessage::information(m_ui->overlay(), tr("外部运行"), tr("请在原控制台查看输出和输入命令。"));
        return;
    }
    // 兼容入口：服务端菜单和 ConnectionsController 按这个名字调用。
    m_serverConsole->open(serverId);
}

void MainWindow::updateServerConsole() {
    // 状态那几行的唯一出处现在在控制器里（见 ServerConsoleController::refresh()）。
    m_serverConsole->refresh();
}

void MainWindow::openServerFolder(const QString &serverId) {
    if (serverId.isEmpty()) {
        return;
    }
    const QString dir = ServerRegistry::describe(serverId).dirPath;
    appendLog(tr("正在打开 %1。").arg(QDir::toNativeSeparators(dir)));
    // 走 QDesktopServices 而不是自己 QProcess 起 explorer.exe（和"打开实例文件夹"同一条路）。
    // 开不了要说一句：静静地什么都不发生，用户只会一遍遍点它。
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(dir))) {
        InlineMessage::warning(m_ui->overlay(), tr("无法打开目录"),
                               tr("无法打开目录：\n%1").arg(QDir::toNativeSeparators(dir)));
    }
}

void MainWindow::repairServer(const QString &serverId) {
    if (serverId.isEmpty()) {
        return;
    }
    if (m_serverWorkspace->isExternalRunning(serverId) || ServerRegistry::worldLockedExternally(serverId)) {
        InlineMessage::warning(m_ui->overlay(), tr("服务端正在运行"), tr("请先停止服务端，再修复启动文件。"));
        return;
    }
    const ServerModel::Info info = ServerRegistry::readMeta(serverId);
    if (info.isEmpty()) {
        // 从外面拖进来的服务端就是这样：盘上有，但那一份"我们记的"不在 ⇒ 不知道它该按
        // 哪一档重装。这句话要给出下一步，不能只说"修不了"。
        InlineMessage::warning(
            m_ui->overlay(), tr("无法重新安装此实例"),
            tr("实例缺少安装记录，无法确定需补充的启动文件。请使用原启动器补齐文件，或重新安装实例。"));
        return;
    }
    ServerInstall::Request request;
    request.flavor = info.flavor;
    request.gameVersion = info.gameVersion;
    request.loaderVersion = info.loaderVersion;
    request.installerVersion = info.installerVersion;
    request.buildId = info.buildId;
    // 当初随它选的附带文件（如 Fabric API）一起补；记录是盘上的文件，读回来过一遍闸口，
    // 读不懂就只修服务端本身。
    QList<VersionManager::ResourceFile> instanceFiles;
    if (!VersionManager::instanceFilesFromJson(info.instanceFiles, &instanceFiles)) instanceFiles.clear();
    installServer(serverId, request, instanceFiles);
}

void MainWindow::removeServer(const QString &serverId) {
    if (serverId.isEmpty()) {
        return;
    }
    const ServerRun::ServerProcess *process = m_serverWorkspace->process(serverId);
    if ((process && process->isRunning()) || ServerRegistry::worldLockedExternally(serverId)) {
        // 跑着的进程还开着这个目录里的文件（世界那几份是它自己在写），先让它停下。
        InlineMessage::warning(m_ui->overlay(), tr("服务端正在运行"),
                               tr("服务端正在运行，请停止运行后再删除。"));
        return;
    }
    const ServerRegistry::Entry entry = ServerRegistry::describe(serverId);
    const QString shown = entry.name.isEmpty() ? serverId : entry.name;
    // 世界正在备份 / 还原：那一趟还在往这个目录里读 / 写，删掉它等于把正在解压的落点
    // 从底下抽走（备份那一趟则会把"删到一半的目录"打进包里）。
    if (m_serverRun->isStarting(serverId)) {
        InlineMessage::warning(m_ui->overlay(), tr("暂时无法删除"), tr("服务端正在准备启动，请稍后再试。"));
        return;
    }
    if (m_serverRun->fileBusy(serverId)) {
        InlineMessage::warning(m_ui->overlay(), tr("暂时无法删除"),
                               tr("「%1」的世界正在备份或还原，请完成后再删除。").arg(shown));
        return;
    }
    // 这是**唯一一处会删用户东西的地方**，而且删的是别人几个月的存档 —— 所以：默认那
    // 一边是「取消」（`defaultYes = false`，回车不会把它删掉）、那颗按钮按危险档染红。
    const bool go = InlineMessage::question(
        m_ui->overlay(), tr("删除服务端"),
        tr("将删除服务端「%1」（含存档、模组与配置）。文件将移至回收站。\n\n确定删除？")
            .arg(shown),
        tr("删除"), tr("取消"), false, true);
    if (!go || entry.dirPath != ServerRegistry::workingDirectory(serverId)) {
        return;
    }
    if (m_serverWorkspace->runningServerIds().contains(serverId) || m_serverRun->isStarting(serverId) ||
        m_serverRun->fileBusy(serverId) || ServerRegistry::worldLockedExternally(serverId)) {
        InlineMessage::warning(m_ui->overlay(), tr("暂时无法删除"), tr("服务端正在使用中，请稍后再试。"));
        return;
    }
    QString problem;
    if (!ServerRegistry::removeServer(serverId, &problem)) {
        InlineMessage::critical(m_ui->overlay(), tr("删除失败"), problem);
        return;
    }
    // 进程对象一起收掉：它现在没在跑，但表里留着的话，下次 `describe()` 同名的那个会
    // 拿到上一辈子的状态（而且行都没了，它再发信号就是对着空气说）。
    m_serverWorkspace->removeProcess(serverId);
    m_serverConsole->forget(serverId);
    appendLog(tr("已删除服务端 %1。").arg(serverId));
    refreshServerList();
}

// ===========================================================================
// 「服务端设置」那一页 —— 这里只留两条薄壳
// ===========================================================================
//
// 这一页的**全部状态**（页对象 / 现在说的是哪个服务端 / 能不能改 / 端口那一次的结论）
// 和决定它的那几条（开页、重摆整页、保存、放弃改动、切页合编辑、体检）都搬进了
// `src/controllers/ServerSettingsPageController` —— 为什么搬、搬走了什么，见那个 .hpp。
//
// 主窗口这边只留两个名字，因为还有三处按名字叫它们：
//
// ① `openServerSettingsPage()`：服务端列表的右键菜单（`ServerMenuController::run()`），
//    以及 mw_check 的 T42（**经元对象系统**驱动 —— 所以它必须继续是 `private slots:`）；
// ② `refreshServerSettingsPage()`：备份收尾那一发（`BackupController` 的宿主回调），
//    以及 `ServerManagementActions` 里那五处"改完盘上那份、把页面重摆一遍"。
//
// NOTE: 其余的（保存 / 放弃 / 合编辑 / 保存带 / 体检）原来也只有这一页自己的信号在叫，
// 搬走之后一个外人都没有，所以**没有留壳** —— 留一个没人叫的空壳只会让人以为"主窗口还管
// 这一页"。

void MainWindow::openServerSettingsPage(const QString &serverId) {
    m_serverSettings->open(serverId);
}

void MainWindow::refreshServerSettingsPage() {
    m_serverSettings->refresh();
}


// ---------------------------------------------------------------------------
// 玩家名单（「玩家管理」）
// ---------------------------------------------------------------------------

void MainWindow::refreshServerPlayers() {
    ServerManagementActions::refreshServerPlayers(this);
}

void MainWindow::addServerPlayer() {
    ServerManagementActions::addServerPlayer(this);
}

void MainWindow::removeServerPlayer(const QString &identity) {
    ServerManagementActions::removeServerPlayer(this, identity);
}

void MainWindow::pickServerResourcePack() {
    ServerManagementActions::pickServerResourcePack(this);
}

QString MainWindow::serverContentFolder() const {
    return ServerManagementActions::serverContentFolder(this);
}

void MainWindow::refreshServerContent() {
    ServerManagementActions::refreshServerContent(this);
}

void MainWindow::addServerContent() {
    ServerManagementActions::addServerContent(this);
}

void MainWindow::toggleServerContent(const QString &name, bool enable) {
    ServerManagementActions::toggleServerContent(this, name, enable);
}

void MainWindow::toggleServerContentFile(const QString &path) {
    changeServerContentFiles({path}, ServerContent::isDisabledName(path)
                                      ? ServerFileAction::Enable : ServerFileAction::Disable);
}

void MainWindow::deleteServerContentFile(const QString &path) {
    changeServerContentFiles({path}, ServerFileAction::Trash);
}

void MainWindow::changeServerContentFiles(const QStringList &paths, ServerFileAction action) {
    const QString id = m_serverSettings->serverId();
    const QString folder = serverContentFolder();
    auto *page = m_serverSettings->settingsPage();
    if (!page || id.isEmpty() || paths.isEmpty() || folder.isEmpty()) return;
    const auto kind = static_cast<ServerContent::Kind>(page->contentKind());
    const bool trash = action == ServerFileAction::Trash;
    const auto editable = [&] {
        const auto *process = m_serverWorkspace->process(id);
        return m_serverSettings->isShowing(id) && m_serverSettings->editable()
            && m_serverSettings->settingsPage() == page && int(kind) == page->contentKind()
            && folder == serverContentFolder() && !m_serverRun->fileBusy(id)
            && !m_serverRun->isStarting(id) && !(process && process->isRunning())
            && !m_serverWorkspace->isExternalRunning(id) && !ServerRegistry::worldLockedExternally(id);
    };
    const auto blocked = [this](const QString &why) {
        InlineMessage::warning(m_ui->overlay(), tr("当前无法修改"), why);
        refreshServerContent();
    };
    if (!editable()) return blocked(MainWindowUI::serverSettingsRunningNote());

    // 批量操作先检查全部目标，避免同名冲突导致只处理了一半。
    struct Change {
        QFileInfo file;
        QString destination;
        qint64 size;
        QDateTime modified;
    };
    QList<Change> changes;
    QStringList names;
    QString problem;
    for (const auto &path : paths) {
        const QFileInfo file(path);
        const auto name = file.fileName();
        if (!file.isAbsolute() || file.absolutePath() != QDir(folder).absolutePath()
            || !file.isFile() || !ServerContent::isContentFileName(kind, name)
            || !ServerWriteGuard::acquireFileInDirectory(id, folder, name, &problem)) {
            return blocked(problem.isEmpty() ? tr("文件位置已变化，请刷新后重试。") : problem);
        }
        if (names.contains(name)) continue;
        QString target;
        if (!trash) {
            target = ServerContent::toggledName(kind, name, action == ServerFileAction::Enable);
            if (target == name) continue;
            if (target.isEmpty() || !ServerWriteGuard::acquireFileInDirectory(id, folder, target, &problem))
                return blocked(problem.isEmpty() ? tr("文件位置已变化，请刷新后重试。") : problem);
            if (QFileInfo::exists(QDir(folder).filePath(target)))
                return blocked(tr("目标名称「%1」已存在，请选择其他名称。").arg(target));
        }
        names.append(name);
        changes.append({file, target, file.size(), file.lastModified()});
    }
    if (changes.isEmpty()) return;
    if (trash && !InlineMessage::question(m_ui->overlay(), tr("移入回收站"),
            tr("将服务端「%1」中的 %2 个文件移入回收站？\n\n%3")
                .arg(id).arg(changes.size()).arg(names.mid(0, 8).join(QLatin1Char('\n'))
                    + (names.size() > 8 ? QStringLiteral("\n…") : QString())),
            tr("移入回收站"), tr("取消"), false)) return;
    if (!editable()) return blocked(MainWindowUI::serverSettingsRunningNote());

    const auto verb = trash ? tr("移入回收站") : action == ServerFileAction::Enable ? tr("启用") : tr("禁用");
    const auto finish = [this, id, verb, total = changes.size()](int done, const QString &reason) {
        const auto result = tr("服务端「%1」%2了 %3 / %4 个文件。").arg(id, verb).arg(done).arg(total);
        appendLog(result);
        if (done != total) InlineMessage::warning(m_ui->overlay(), result, reason);
        if (m_serverSettings->isShowing(id)) refreshServerContent();
    };
    const auto validate = [id, folder](const Change &change) {
        const QString name = change.file.fileName();
        const QFileInfo current(QDir(folder).filePath(name));
        QString reason;
        if (!ServerWriteGuard::acquireFileInDirectory(id, folder, name, &reason)
            || !current.isFile() || current.size() != change.size || current.lastModified() != change.modified)
            return reason.isEmpty() ? tr("文件「%1」已变化，请刷新后重试。").arg(name) : reason;
        if (!change.destination.isEmpty() &&
            !ServerWriteGuard::acquireFileInDirectory(id, folder, change.destination, &reason))
            return reason.isEmpty() ? tr("文件位置已变化，请刷新后重试。") : reason;
        return QString();
    };
    if (trash) {
        int done = 0;
        for (const auto &change : changes) {
            problem = validate(change);
            if (!problem.isEmpty() || !moveToRecycleBin(change.file.absoluteFilePath(), &problem)) break;
            ++done;
        }
        return finish(done, problem);
    }

    // 等待期间占用原服务端，防止再次开关、启动或更新。换页、换目录或关闭窗口后停止本批。
    const auto current = [this, id, folder, kind, page = QPointer<ServerSettingsPage>(page),
                          visible = page->isVisible(), root = AppPaths::minecraftDir()] {
        return page && (!visible || page->isVisible()) && root == AppPaths::minecraftDir()
            && m_serverSettings->isShowing(id) && m_serverSettings->settingsPage() == page
            && int(kind) == page->contentKind() && serverContentFolder() == folder;
    };
    auto batch = std::make_shared<FileRename::ToggleBatch>();
    batch->stopOnFailure = true;
    for (const auto &change : changes)
        batch->moves.append(FileRename::Move{change.file.absoluteFilePath(), QDir(folder).filePath(change.destination)});
    batch->validate = [this, id, current, validate, changes](qsizetype index, const FileRename::Move &) {
        if (!current()) return tr("文件位置已变化，请刷新后重试。");
        const auto *process = m_serverWorkspace->process(id);
        if (!m_serverSettings->editable() || m_serverRun->isStarting(id) || (process && process->isRunning())
            || m_serverWorkspace->isExternalRunning(id) || ServerRegistry::worldLockedExternally(id))
            return MainWindowUI::serverSettingsRunningNote();
        return validate(changes.at(index));
    };
    batch->finished = [this, id, current, finish](const QList<FileRename::Move> &moves) {
        m_serverRun->setFileBusy(id, false);
        if (!current()) return;
        int done = 0;
        for (const auto &move : moves) {
            if (!move.moved)
                return finish(done, tr("无法将「%1」改为「%2」：%3")
                    .arg(QFileInfo(move.from).fileName(), QFileInfo(move.to).fileName(), move.problem));
            ++done;
        }
        finish(done, {});
    };
    m_serverRun->setFileBusy(id, true);
    batch->run(this);
}

void MainWindow::checkServerModUpdates(const QString &serverId) {
    if (m_instanceUpdateCheck != nullptr && !serverId.isEmpty()) {
        m_instanceUpdateCheck->checkServerUpdates(serverId);
    }
}

void MainWindow::pushServerModUpdates(const QString &serverId) {
    if (m_serverSettings == nullptr || !m_serverSettings->isShowing(serverId)) return;
    ServerSettingsPage *page = m_serverSettings->settingsPage();
    if (!page || !page->contentFilesPage() || page->contentKind() != int(ServerContent::Kind::Mods)) return;
    const QString key = QStringLiteral("server:") + serverId;
    const auto it = m_instanceOutdatedPaths.constFind(key);
    const bool checked = it != m_instanceOutdatedPaths.constEnd();
    page->contentFilesPage()->setUpdateResult(checked ? it.value() : QStringList(), checked);
}

void MainWindow::showServerContentFileInfo(const QString &path) {
    const QFileInfo info(path);
    if (!info.isFile()) {
        refreshServerContent();
        return;
    }
    const QString name = info.fileName();
    const bool disabled = ServerContent::isDisabledName(name);
    QString text = tr("名称：%1\n大小：%2\n修改时间：%3\n状态：%4\n\n路径：%5")
                       .arg(name, BackupFiles::sizeText(info.size()),
                            info.lastModified().toLocalTime().toString(
                                QStringLiteral("yyyy-MM-dd HH:mm")),
                            disabled ? tr("已禁用") : tr("启用中"),
                            QDir::toNativeSeparators(path));
    InlineMessage::information(m_ui->overlay(), tr("文件信息"), text);
}

void MainWindow::openServerContentFolder() {
    ServerManagementActions::openServerContentFolder(this);
}

void MainWindow::kickServerPlayer(const QString &name) {
    ServerManagementActions::kickServerPlayer(this, name);
}

void MainWindow::runServerCheckAction(const QString &token) {
    ServerManagementActions::runServerCheckAction(this, token);
}

QString MainWindow::serverWorldName(const QString &serverId) const {
    return ServerManagementActions::serverWorldName(this, serverId);
}

QString MainWindow::serverWorldDir(const QString &serverId) const {
    return ServerManagementActions::serverWorldDir(this, serverId);
}

int MainWindow::serverWorldBackupCount(const QString &serverId) const {
    return ServerManagementActions::serverWorldBackupCount(this, serverId);
}

void MainWindow::backupServerWorld(const QString &serverId) {
    ServerManagementActions::backupServerWorld(this, serverId);
}

void MainWindow::restoreServerWorldBackup(const QString &serverId, const QString &zipPath) {
    ServerManagementActions::restoreServerWorldBackup(this, serverId, zipPath);
}

void MainWindow::deleteServerBackup(const QString &zipPath) {
    ServerManagementActions::deleteServerBackup(this, zipPath);
}

bool MainWindow::ensureServerEula(const QString &serverId) {
    // 已经写着接受 = 直接放行（`ServerRegistry::readEula()` 是判据的唯一出处，它自己也
    // 就是 `ServerModel::eulaAccepted()` 的落点）。
    if (ServerRegistry::readEula(serverId)) {
        return true;
    }
    OverlayHost *overlay = m_ui == nullptr ? nullptr : m_ui->overlay();
    if (overlay == nullptr) {
        return false;
    }
    // 默认那一颗给 **-1**：这一格上一颗都不许被回车打中 —— "把同意两个字打在屏幕上"
    // 这件事不能被一次误按回车办了。
    InlineMessageBox box(MessageKind::Question, ServerRun::eulaPromptTitle(),
                         ServerRun::eulaPromptText(),
                         QStringList{tr("同意并启动"), tr("取消")}, -1, -1);
    // 勾选框和「同意并启动」绑在一起：没勾之前那一颗是灰的（见 setCheckBox() 那段）。
    box.setCheckBox(ServerRun::eulaCheckBoxText(), 0);
    box.setLink(ServerRun::eulaLinkText(), ServerRun::eulaUrl());
    // 那一行链接被点了 ⇒ **由这一层开**（和"打开实例文件夹"同一条路：要写日志、开不了
    // 要说一句）。那一页自己不开浏览器（见 setLink() 那段）。
    connect(&box, &InlineMessageBox::linkActivated, this, [this](const QString &url) {
        if (url.isEmpty()) {
            return;
        }
        appendLog(tr("正在打开 %1。").arg(url));
        if (!QDesktopServices::openUrl(QUrl(url))) {
            InlineMessage::warning(m_ui->overlay(), tr("无法打开默认浏览器"),
                                   tr("无法打开此网址：\n%1").arg(url));
        }
    });
    overlay->execPrompt(&box, false);
    // 两道都要过：点了「同意并启动」**并且**那个框是勾上的。只按前者的话，那个勾就成了
    // 摆设（而那正是"只有你自己摁出来"这句话唯一的技术落点）。
    if (box.clickedIndex() != 0 || !box.checkBoxChecked()) {
        appendLog(tr("未接受 EULA，%1 未启动。").arg(serverId));
        return false;
    }
    QString problem;
    if (!ServerRegistry::acceptEula(serverId, &problem)) {
        InlineMessage::critical(m_ui->overlay(), tr("无法写入 eula.txt"), problem);
        return false;
    }
    appendLog(tr("%1：已接受 EULA，已将 eula=true 写入 eula.txt。").arg(serverId));
    return true;
}

ServerInstall::Plan MainWindow::serverLaunchPlan(const QString &serverId, QString *problem) const {
    return ServerWorkspaceController::launchPlan(serverId, problem);
}

void MainWindow::updateServerRow(const QString &serverId) {
    QTreeWidget *tree = m_ui == nullptr ? nullptr : m_ui->getServerList();
    if (tree == nullptr || serverId.isEmpty()) {
        return;
    }
    QTreeWidgetItem *item = nullptr;
    for (int i = 0; i < tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *candidate = tree->topLevelItem(i);
        if (candidate != nullptr
            && candidate->data(0, Qt::UserRole).toString() == serverId) {
            item = candidate;
            break;
        }
    }
    if (item == nullptr) {
        return;  // 这一行已经不在列表里了（删掉了 / 还没重扫出来）
    }
    fillServerRow(item, ServerRegistry::describe(serverId), m_serverWorkspace->process(serverId),
                  m_serverRun->isStarting(serverId), m_serverWorkspace->isExternalRunning(serverId));
    applyServerListFilters();
}

void MainWindow::onServerStatusChanged(const QString &serverId, ServerModel::Status status) {
    if (status == ServerModel::Status::Running) {
        m_serverRun->onReady(serverId);
    } else if (status == ServerModel::Status::Starting) {
        m_serverConsole->clearLog(serverId);
    }
    m_serverConsole->onServerStateChanged(serverId, status);
    updateServerRow(serverId);
    updateServerConsole();
    // 设置页正开着这一个服务端：顶上那两句状态和整页只读闸要同一次跟着翻。**只翻这一套**
    // —— 整页重摆会把用户还没保存的改动冲掉（见 `refreshRunStateIfShowing()`）。
    m_serverSettings->refreshRunStateIfShowing(serverId);
    // 底栏左下角那一格是**全局**的：服务端起/停也要让那里从「暂无实例或服务端」翻成
    // 「服务端运行中」（见 `updateBottomBarRunState()` 里那段）。这一发很轻（只看会话表 +
    // 服务端那几张表），按状态变一次来一发没关系。
    updateBottomBarRunState();
    appendLog(tr("%1：%2").arg(serverId, ServerModel::statusName(status)));
}

void MainWindow::onServerLineAppended(const QString &serverId, const QString &line) {
    // 启动器日志里留一份（排查"它怎么起不来"时我们要的就是它自己的原话）。
    // 只有长到离谱的那些才截断，而且**只截写进日志的这一份** —— 控制台那一页照旧是原话。
    QString logged = line;
    if (logged.size() > kMaxLoggedServerLineChars) {
        logged = logged.left(kMaxLoggedServerLineChars) + tr("…（此行过长，已截断）");
    }
    appendLog(QStringLiteral("[%1] %2").arg(serverId, logged));
    // 控制台那一页正开着它的话，这一行也进那一页（认人认"这一页现在说的是谁"，见控制器）。
    m_serverConsole->appendLine(serverId, line);
}

void MainWindow::onServerForceKillAvailable(const QString &serverId) {
    const ServerRun::ServerProcess *process = m_serverWorkspace->process(serverId);
    const int seconds = (process != nullptr ? process->gracefulMs() : 0) / 1000;
    appendLog(tr("%1：%2").arg(serverId, ServerRun::forceKillNote(seconds)));
    // 正开着它那一页的话，往控制台里也插一行 + 把状态重摆一遍（那颗按钮为什么突然亮了
    // 得有个说法）—— 页不在就不做，判据在控制器里。
    m_serverConsole->announceForceKill(serverId, seconds);
    updateServerRow(serverId);
    updateBottomBarRunState();
}

int MainWindow::countServerMods(const QString &dirPath) {
    return ServerWorkspaceController::countEnabledMods(dirPath);
}

qint64 MainWindow::serverWorldBytes(const QString &dirPath) {
    return ServerWorkspaceController::defaultWorldBytes(dirPath);
}

void MainWindow::updateNewServerSummary(NewServerPage *page) {
    if (page == nullptr) {
        return;
    }
    // 名字先过一遍（洗空了就没得建）。
    const QString desiredId = ServerRegistry::sanitizeId(page->serverName());
    if (desiredId.isEmpty()) {
        page->setTargetDir(QString());
        page->setSummary(QString(), tr("请先填写名称（将作为目录名）。"));
        return;
    }
    // 「目录」那一行：服务端根目录只有一份（`<数据目录>/servers`，就是左栏那一列里的根），
    // 这一格是**算出来的** —— 走的和按下「创建」之后真建的那一个**同一条路**（sanitize →
    // unique），所以这一行写的地址和它最后落在盘上的那一个是同一个。
    page->setTargetDir(QDir::toNativeSeparators(
        AppPaths::serverDir(ServerRegistry::uniqueServerId(desiredId))));

    // 再让 `ServerInstall` 判这一份填法成不成立（缺哪一格它会说人话）。
    ServerInstall::Request request;
    ServerInstall::Flavor flavor = ServerInstall::Flavor::Vanilla;
    if (ServerInstall::flavorFromToken(page->flavorToken(), &flavor)) {
        request.flavor = flavor;
    }
    // Spigot：这一轮没接（官方不发成品，要用它的 BuildTools 现编，那一步要本机有 git）。
    // **那一档故意留在下拉框里**（用户得知道有这一档），选中它时明说原因，并把
    // 「创建」收起来 —— 不留一颗按下去什么都不发生的按钮。
    // 判据读的是 `ServerInstallRun::flavorSupported()` 这一个出处。
    if (!ServerInstallRun::flavorSupported(request.flavor)) {
        page->setSummary(QString(), ServerInstallRun::unsupportedReason(request.flavor));
        return;
    }
    request.gameVersion = page->gameVersion();
    request.loaderVersion = page->loaderVersion();
    request.installerVersion = page->installerVersion();
    request.buildId = page->buildId();
    const ServerInstall::Plan plan = ServerInstall::planFor(request);
    if (!plan.ok) {
        // `planFor` 给的 `problem` 就是给用户看的那句话（那一层承诺过）。
        page->setSummary(QString(), plan.problem);
        return;
    }
    // 成立了：**不再摆"这一档要下什么、按下去会发生什么"那一段说明** —— 用户点名
    // 那是废话（下载地址联不联网、jar 放哪、进度在任务中心，界面上不必先讲一遍）。
    // 这里只把上一档留下的问题句清掉；真正拦人的那几句（填法不成立 / 这一档不支持）
    // 由上面那几处 `setSummary(…, problem)` 露出来。
    page->setSummary(QString(), QString());
}

// ---------- 整合包的服务端包：下完 → 解压成一台服务端 ----------

void MainWindow::installServerPackArchive(const QString &archivePath, const QString &serverName,
                                          const QString &packTitle, const QString &gameRoot,
                                          Tasks::TaskId task) {
    if (m_ui == nullptr) {
        return;
    }
    const auto step = [this, task](int index, Tasks::TaskStepState state, const QString &note = QString()) {
        if (task == Tasks::invalidTaskId() || !m_activityCenter->tasks()->has(task)) {
            return;
        }
        m_activityCenter->tasks()->setStepState(task, index, state, note);
    };
    // 失败：任务中心那一项记失败（带原因）、日志一行、弹一句。**盘上那一份不删** ——
    // 和服务端安装一个规矩：半成品永远停在「未安装」，不替用户删东西。
    //
    // NOTE: 这两个闭包都要**按值**收（`task` / `packTitle` 是形参）—— 解压是后台线程，
    // 回调回到主线程时这个函数早就返回了，按引用收就是悬空。
    const auto fail = [this, task, packTitle, step](int failedStep, const QString &why) {
        appendLog(TextMarks::failed(tr("服务端包「%1」安装失败：%2").arg(packTitle, why)));
        step(failedStep, Tasks::TaskStepState::Failed, why);
        if (task != Tasks::invalidTaskId() && m_activityCenter->tasks()->has(task)) {
            finishTask(task, false, why);
        }
        InlineMessage::warning(m_ui->overlay(), tr("服务端包安装失败"), why);
        refreshServerList();
    };

    if (QDir(AppPaths::minecraftDir()) != QDir(gameRoot)) {
        fail(1, tr("游戏目录已切换，未解压服务端包。"));
        return;
    }
    if (!QFileInfo(archivePath).isFile()) {
        fail(1, tr("服务端包文件不在：%1").arg(QDir::toNativeSeparators(archivePath)));
        return;
    }
    QString problem;
    if (!ServerRegistry::ensureRoot(&problem)) {
        fail(1, problem);
        return;
    }
    const QString desired = ServerRegistry::sanitizeId(serverName);
    if (desired.isEmpty()) {
        fail(1, tr("此名称不能用作目录名，请重新下载并更换名称。"));
        return;
    }
    const QString serverId = ServerRegistry::uniqueServerId(desired);
    ServerModel::Info info;
    info.name = serverName;
    // flavor **不替它猜**：`describe()` 按盘上的文件反推（和用户从外面拖进来一台服务端
    // 同一条路），所以 `.wtfml-server` 里只记名字。
    if (!ServerRegistry::createServer(serverId, info, &problem)) {
        fail(1, problem);
        return;
    }

    struct ExtractResult {
        bool ok = false;
        QString error;
        int extracted = 0;
    };
    const auto result = std::make_shared<ExtractResult>();
    const QString serverDir = AppPaths::serverDir(serverId);
    const QString listWhat = tr("读取服务端包条目列表");
    // 解压在**后台线程**（服务端包动辄几百 MB 到一两个 G，同步解会把界面钉死几分钟；
    // 整合包导入那条路也是这么干的）。回调回到主线程再核对、收尾。
    auto *watcher = new QFutureWatcher<void>(this);
    connect(watcher, &QFutureWatcher<void>::finished, this,
            [this, watcher, result, serverId, packTitle, task, step, fail] {
        watcher->deleteLater();
        if (!result->ok) {
            fail(1, result->error.isEmpty() ? tr("解压服务端包失败。") : result->error);
            return;
        }
        step(1, Tasks::TaskStepState::Done);
        step(2, Tasks::TaskStepState::Running, tr("正在核对启动入口…"));
        QString describeProblem;
        const ServerRegistry::Entry entry = ServerRegistry::describe(serverId, &describeProblem);
        if (!entry.installed) {
            // 入口没找到：把 `describe()` 自己那句原因给出去（它分得清「缺哪个文件」和
            // 「根下有好几个 JAR」），别自己另编一句。
            const QString why = !entry.launchJarProblem.isEmpty()
                                    ? entry.launchJarProblem
                                    : (!entry.note.isEmpty() ? entry.note
                                                             : tr("解压后没有找到可启动的服务端入口。"));
            fail(2, why);
            return;
        }
        step(2, Tasks::TaskStepState::Done);
        appendLog(TextMarks::done(tr("服务端包「%1」已解压为服务端「%2」（%3 个文件）。")
                                     .arg(packTitle, serverId)
                                     .arg(result->extracted)));
        refreshServerList();
        // 装好的那一行就在「管理 → 服务端」里：切过去（和「新建服务端」建成之后同一条路）。
        setInstanceMode(MainWindowUI::InstanceMode::Server);
        if (QTabWidget *tabs = m_ui->getTabWidget()) {
            const int tab = MainWindowUI::instancesTabIndex();
            if (tab >= 0 && tab < tabs->count()) {
                tabs->setCurrentIndex(tab);
            }
        }
        if (task != Tasks::invalidTaskId() && m_activityCenter->tasks()->has(task)) {
            finishTask(task, true, QString());
        }
        showStartNotice(tr("服务端包「%1」已解压为服务端「%2」。").arg(packTitle, serverId));
    });
    watcher->setFuture(QtConcurrent::run([result, archivePath, serverDir, listWhat] {
        QStringList entries;
        QString listProblem;
        const ZipUtil::EntryStatus listed =
            ZipUtil::listEntries(archivePath, &entries, &listProblem, listWhat);
        if (listed != ZipUtil::EntryStatus::Ok) {
            // 不是压缩包和读失败是两句话（`listEntries` 对前者一个字都不给）。
            result->error = listed == ZipUtil::EntryStatus::NotAnArchive
                                ? QCoreApplication::translate("MainWindow", "服务端包不是可读的压缩包。")
                                : listProblem;
            return;
        }
        // 套了一层目录的那种包要把那一层剥掉（判据见 ServerModel::archiveWrapperPrefix）。
        const QString prefix = ServerModel::archiveWrapperPrefix(entries);
        QString extractProblem;
        result->ok = ZipUtil::extractSubtrees({archivePath}, serverDir, {prefix}, &result->extracted,
                                              &extractProblem);
        if (!result->ok) {
            result->error = extractProblem;
        }
    }));
}

