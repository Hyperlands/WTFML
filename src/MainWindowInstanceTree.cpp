/**
 * @file MainWindowInstanceTree.cpp
 * @brief 实例树、已安装版本下拉框、«启动» 那一行的投影：谁在忙、谁不能启动、树画成什么样。
 *
 * 【为什么单独一个翻译单元】
 *
 * 这一片的主语是"界面上列出来的那些实例和版本"：`installingVersionIds()`（谁不能启动的
 * 唯一出处）、`refreshInstalledVersions()`（下拉框 + 可启动清单）、`rebuildInstanceTree()`
 * （分组树）、`updateInstanceTreeRunState()` / `updateStartButtonText()`（运行态与按钮上那句
 * 字），以及在线版本清单 `refreshAvailableVersions()`。它不碰启动本身、不碰下载批次 ——
 * 从 `MainWindow.cpp` 分出来，"启动按钮为什么灰着"不必在整扇窗里翻。
 *
 * 【判据不在这一层】
 *
 * 一个实例能不能启动：`installingVersionIds()` 与那几个 busy 计数（`m_fileOperationOccupancy`）
 * 是唯一判据，主窗口别处只问它们；分组与排序的规则在 `manage/InstanceFilter`；显示名在
 * `manage/VersionDisplay` 那一套 `displayParts()` 里。
 */

#include "MainWindow.hpp"

// Linux 移植：相邻头文件引用使用 Windows 路径分隔符，Linux 编译需改用正斜杠。
#include "../ui/VersionIcons.hpp"
#include "../ui/ListRowDelegate.hpp"
#include "controllers/DownloadBatchController.hpp"
#include "controllers/AgentController.hpp"
#include "controllers/InstallPageController.hpp"
#include "controllers/GameSessionController.hpp"
#include "controllers/LaunchController.hpp"
#include "controllers/MainWindowViewData.hpp"
#include "controllers/PresetController.hpp"
#include "manage/InstanceFilter.hpp"
#include "manage/InstanceGroupStore.hpp"
#include "manage/LaunchHistory.hpp"
#include "manage/VersionManager.hpp"
#include "settings/LauncherSettings.hpp"
#include "server/ServerRegistry.hpp"
#include "util/AppPaths.hpp"
#include "util/DirectoryChangeWatch.hpp"

#include <QCollator>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QList>
#include <QPushButton>
#include <QSet>
#include <QSignalBlocker>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QTreeWidgetItemIterator>
#include <algorithm>

using namespace MainWindowViewData;

namespace {

void applyInstanceListRow(QTreeWidgetItem *item, const QString &id, InstanceListRowText labels,
                          const LaunchHistory::PlayTime &playTime, bool running, bool busy, bool starting) {
    QString tooltip = QDir::toNativeSeparators(AppPaths::versionDir(id));
    if (playTime.totalMs > 0) {
        tooltip += QLatin1Char('\n') + MainWindow::tr("游玩 %1").arg(LaunchHistory::playTimeText(playTime.totalMs));
    }
    if (starting) {
        labels.title += MainWindow::tr("（启动中）");
    } else if (running) {
        labels.title += MainWindowUI::instanceRunningSuffixText();
    }
    if (busy) {
        labels.title += MainWindow::tr("（文件操作中）");
        tooltip = MainWindow::tr("正在处理实例文件，完成后可再次启动或修改。");
    }
    item->setText(0, labels.title);
    item->setData(0, ListRowDelegate::SubtitleRole, labels.subtitle);
    item->setToolTip(0, tooltip);
    item->setData(0, ListRowDelegate::LaunchKindRole,
                  static_cast<int>(starting ? ListRowDelegate::LaunchKind::Busy : ListRowDelegate::LaunchKind::Start));
    item->setData(0, ListRowDelegate::LaunchTextRole, starting ? MainWindow::tr("启动中") : QString());
}

}  // namespace

bool MainWindow::InstancePageRow::operator==(const InstancePageRow &other) const {
    const auto samePixmap = [](const QPixmap &first, const QPixmap &second) {
        return first.cacheKey() == second.cacheKey()
            || (first.devicePixelRatio() == second.devicePixelRatio() && first.toImage() == second.toImage());
    };
    return text.title == other.text.title && text.subtitle == other.text.subtitle
        && loaderLabel == other.loaderLabel && searchTexts == other.searchTexts
        && instanceKey == other.instanceKey
        && samePixmap(mark, other.mark) && samePixmap(cover, other.cover)
        && samePixmap(metaMark, other.metaMark);
}

void MainWindow::markFileOperationBusy(const QString &versionId) {
    // 判据（引用计数、空 id、成对释放、没记过不许变负）都在 `FileOperationOccupancy`
    // 那一层：见 tests/core_modules/FileOperationOccupancyTests.cpp 的 FO 段。
    m_fileOperationOccupancy.mark(versionId);
}

void MainWindow::releaseFileOperationBusy(const QString &versionId) {
    m_fileOperationOccupancy.release(versionId);
}

QSet<QString> MainWindow::installingVersionIds() const {
    // 三个来源合起来才是"现在**不能启动**的那几个实例"。分开记是因为它们覆盖的时段
    // 不一样：VersionManager 那个只在一批文件真的在写的时候非空，而"点了导入、还在拉
    // 版本表"那几段是界面自己记的（数据层那会儿连批都还没开）。
    // 后台搬文件（模组迁移 / 「迁移」「升级副本」）两个入口共用这一份名单。
    QSet<QString> ids = m_fileOperationOccupancy.instanceIds();
    if (m_downloadBatches && m_downloadBatches->isRestoring()) {
        const auto all = QDir(AppPaths::versionsDir()).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const auto &id : all) {
            if (!id.startsWith(QLatin1Char('.'))) ids.insert(id);
        }
    }
    const QString busy = m_versionManager->busyVersionId();
    if (!busy.isEmpty()) {
        ids.insert(busy);
    }
    // 那四档界面自己记的占用（导入 / 安装 / 补全 / 预取）只在"用户点的是它"那一刻置上、
    // 终态时清掉，覆盖面比 VersionManager 那个宽 —— 正好补上前奏那几段。
    ids.unite(m_installOccupancy.instanceIds());
    return ids;
}

void MainWindow::refreshInstalledVersions() {
    // 同步那条路：改名 / 删实例 / 下载收尾 / 改设置这些"用户刚做完一件事、要立刻看见"的场合
    // 用。扫的是本地磁盘（.minecraft/versions/<id>/<id>.jar），实例少时是几毫秒。
    //
    // 版本清单从网络回来那一下（20 份 63 ms、200 份 116 ms）走异步那条：见
    // `refreshInstalledVersionsAsync()`。
    ++m_installedRefreshToken;
    // 识别不出来的版本只在第一次上报：本函数一次会话会被调很多次（构造、下载完成、
    // 换文件夹都会走一遍），每回都报就是刷屏。第一次报过之后连扫都不扫了 —— 传
    // nullptr 时 installedVersions() 走的是不带 out 参数的那条路径。
    QStringList warnings;
    const QStringList installed = m_versionManager->installedVersions(
        m_reportedUnrecognizedVersions ? nullptr : &warnings);
    applyInstalledVersions(installed, warnings, /*background=*/false);
}

void MainWindow::refreshInstalledVersionsAsync() {
    // **不扫盘、不动界面**：只把请求发出去。结果回来之前下拉框和实例树保持上一次的样子
    // （`installedVersionsScanned` 的接收端在 MainWindow 构造里接好了）。
    m_pendingInstalledRefreshToken = ++m_installedRefreshToken;
    m_versionManager->requestInstalledVersions(!m_reportedUnrecognizedVersions);
}

void MainWindow::applyInstalledVersions(const QStringList &installed,
                                        const QStringList &warnings, bool background) {
    QElapsedTimer refreshTimer;
    refreshTimer.start();
    if (!m_versionsWatch) {
        m_versionsWatch = new DirectoryChangeWatch(this, [this] { refreshInstalledVersionsAsync(); });
        m_serversWatch = new DirectoryChangeWatch(this, [this] { refreshServerList(); });
    }
    const QDir versionsDir(AppPaths::versionsDir());
    QStringList watchedPaths{versionsDir.absolutePath()};
    for (const QFileInfo &dir : versionsDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
        if (!dir.isJunction()) {
            watchedPaths.append(dir.absoluteFilePath());
            watchedPaths.append(QDir(dir.absoluteFilePath()).filePath(AppPaths::versionMetaFileName()));
        }
    }
    m_versionsWatch->setPaths(watchedPaths);
    m_serversWatch->setPaths({ServerRegistry::rootDir()});
    if (!warnings.isEmpty()) {
        m_reportedUnrecognizedVersions = true;
        for (const QString &warning : warnings) {
            appendLog(warning);
        }
    }

    QComboBox *combo = m_ui->getInstalledVersionCombo();
    // 还在下载/安装的那几个**先不出现在启动选项里**：一份文件没下全的实例列在下拉框里，
    // 用户点它就是启动一个文件不全的版本（游戏崩在缺库上，而且看不出原因）。
    //
    // NOTE: 这一步同时把"启动"和"下载"两件事**按版本**分开了：装 1.20.1 的这十来分钟里，
    // 早就装好的 1.18.2 照样在列表里、照样能启动（见 onStartButtonClicked 里的闸口）。
    // **不能**改成"有任何一批下载在跑，启动按钮就整片灰掉+下拉框禁用"：那既拦不住真正
    // 危险的那一种，又把完全无关的另一种一起堵死了。
    const QSet<QString> installing = installingVersionIds();
    const QString writing = m_versionManager->busyVersionId();
    m_instanceFilteredByResourceDownload = !writing.isEmpty() && installed.contains(writing)
        && !m_versionManager->activeResourceDownloadPaths().isEmpty();
    QStringList launchable;
    launchable.reserve(installed.size());
    for (const QString &id : installed) {
        if (!installing.contains(id)) {
            launchable.append(id);
        }
    }

    QList<VersionDisplayParts> parts;
    QList<VersionDisplayParts> managementParts;
    QSet<QString> previouslyVisible;
    for (const VersionDisplayParts &part : m_instancePageParts) {
        previouslyVisible.insert(part.id);
    }
    parts.reserve(launchable.size());
    managementParts.reserve(installed.size());
    for (const QString &id : installed) {
        // 每个版本读一次 <id>/wtfml.meta（几百字节的可选文件，绝大多数版本没有），
        // 再把只有版本 json 才说得出口的那两格补上（realVersion / loaderName）。
        // 这个文件会被外面改写（用户手写、别的启动器），所以读侧缓存靠"在不在 + 修改
        // 时刻 + 字节数"失效，重命名这类走写侧的路写完当场丢掉那一格 —— 见
        // VersionManager::readVersionMeta()。本函数之后 instanceKey() / homeGroupIdOf()
        // 还要再问同一个文件两三次，那些问都落在同一格上。
        //
        // NOTE: 补齐后的这一份是**下拉框、主页、实例列表共用的**（`instanceTitle()` 的判据
        // 要拿游戏版本和加载器名去比"目录名是不是默认名"）。只拿纯 meta 的那一份去算，
        // 主页与列表就会给同一个实例报出两个名字。
        const VersionDisplayParts part = m_versionManager->resolvedDisplayParts(id);
        if (!installing.contains(id)) {
            parts.append(part);
        }
        // 文件操作只暂时禁止启动，不应让已经安装的实例从管理页消失。
        // 尚在安装、之前没露过面的新实例仍然不出现。
        if (!installing.contains(id)
            || (m_fileOperationOccupancy.contains(id) && previouslyVisible.contains(id))) {
            managementParts.append(part);
        }
    }
    // 第一次用这一份 .minecraft：把默认组（收藏 / 可装模组 / 整合包 / 原版 / 快照版 /
    // 远古版 / 愚人节版）种进去。
    //
    // 时机就选在这里：**有实例可摆**的时候才种（一个实例都没有时种下去，树里就是七个
    // 空组头加一个「未分组」，纯噪声）。这个函数每次刷实例都走一遍，但种只在文件还不
    // 存在的那一次真的发生（见 seedDefaultGroups()），代价是一次 QFile::exists。
    //
    // NOTE: 挡住信号。这一趟本来就要把树重画一遍（下面那一段），而 groupsChanged 接的
    // 正是本函数 —— 不挡的话会把自己再叫一遍，白扫一次盘。
    // NOTE: 只在文件不存在时种，所以这是**一次**的事：用户把默认组删光之后不会再长回来
    // （"默认可以删"就体现在 seedDefaultGroups() 里）。
    // NOTE: 种不下去（盘写不了）只说一句日志 —— 默认组是锦上添花，"没分过组就
    // 平铺"的样子照样能用，为它弹一个框反而吓人。
    if (!parts.isEmpty()) {
        const QSignalBlocker blocker(m_groupStore);
        QString seedError;
        if (!m_groupStore->seedDefaultGroups(&seedError)) {
            appendLog(seedError);
        }
    }

    // 主页上"已安装版本"只有下拉框这一个控件（右栏那张列表不存在，见
    // MainWindowUI 里主页那一段），所以这里只灌下拉框，同步选中项也只剩实例页那张列表。
    // 灌之前记下原来的当前实例和它的位置：被删时顺延到同一位置（resolveCurrentInstance()）。
    const QString previousCurrent = selectedVersionId(combo);
    const int previousIndex = combo->currentIndex();
    fillVersionCombo(combo, parts);

    QHash<QString, InstancePageRow> managementRows;
    managementRows.reserve(managementParts.size());
    for (const VersionDisplayParts &part : managementParts) {
        // `part` 已经是 `resolvedDisplayParts()` 补齐过的那一份（上面那个循环），这里不再
        // 重算一遍 —— 列表行与下拉框、主页共用同一份，名字才只会有一份。
        const VersionDisplayParts &rowParts = part;
        InstancePageRow row;
        row.text = formatInstanceListRow(rowParts);
        row.loaderLabel = rowParts.loaderName.isEmpty()
            ? MainWindowViewData::instanceChannelLabel(m_versionManager, part.id)
            : (rowParts.loaderName + QLatin1Char(' ') + rowParts.loaderVersion).trimmed();
        // 搜索材料在这里算一次（`rowParts.realVersion` 上面已经从 meta / 版本 json 补齐）——
        // 搜索框每敲一个字都会重建整棵树，不能在那条路径上回读版本 json。
        row.searchTexts = InstanceFilter::textsFor(rowParts, rowParts.loaderName,
                                                   rowParts.loaderVersion, rowParts.realVersion);
        row.instanceKey = instanceKey(part.id);
        const int iconSize = MainWindowUI::instanceTreeIconSize();
        row.mark = instanceRowMark(part, m_versionManager, iconSize);
        row.cover = instanceCoverMark(part, 48);
        row.metaMark = row.mark;
        if (!part.icon.isEmpty()) {
            VersionDisplayParts plain = part;
            plain.icon.clear();
            row.metaMark = instanceRowMark(plain, m_versionManager, iconSize);
        }
        managementRows.insert(part.id, std::move(row));
    }
    // 排序键取自**列表上那一行写的标题**，不是只看 wtfml.meta 的 name：从别的启动器
    // 搬来的实例没有 meta，标题是目录名（`海波篮子`、`fabric-loader-0.20.1-26.3`），
    // 对用户来说那就是它的名字；只拿 meta 判会把它们全归进"没取名"，按时间排到后面。
    // 判据是"标题 != 这个实例的版本"，与 `formatInstanceListRow()` 同一个出处：
    // 目录名正好是版本 / 版本-加载器时那一行本来就只写版本，也就算没取名。
    QHash<QString, QString> sortNames;
    QHash<QString, QDateTime> releaseDates;
    QHash<QString, QDateTime> gameDates;
    for (const auto &channel : m_versionManager->availableVersionChannels()) {
        for (const auto &version : channel.versions) {
            gameDates.insert(version.id, QDateTime::fromString(version.releaseTime, Qt::ISODate));
        }
    }
    for (const auto &part : managementParts) {
        const QString title = formatInstanceListRow(part).title;
        QString displayVersion = m_versionManager->instanceDisplayGameVersion(part.id);
        if (displayVersion.isEmpty()) displayVersion = part.realVersion;
        if (displayVersion.isEmpty()) displayVersion = part.id;
        if (!title.isEmpty() && title.compare(displayVersion, Qt::CaseInsensitive) != 0) {
            sortNames.insert(part.id, title);
            continue;
        }
        if (!gameDates.contains(displayVersion) && !displayVersion.isEmpty()) {
            const auto json = m_versionManager->getVersionJson(displayVersion);
            gameDates.insert(displayVersion,
                             QDateTime::fromString(json.value(QStringLiteral("releaseTime")).toString(), Qt::ISODate));
        }
        auto date = gameDates.value(displayVersion);
        if (!date.isValid()) {
            const auto json = m_versionManager->getVersionJson(part.id);
            date = QDateTime::fromString(json.value(QStringLiteral("releaseTime")).toString(), Qt::ISODate);
        }
        releaseDates.insert(part.id, date);
    }
    QCollator names;
    names.setCaseSensitivity(Qt::CaseInsensitive);
    std::sort(managementParts.begin(), managementParts.end(), [&](const auto &left, const auto &right) {
        const QString leftName = sortNames.value(left.id);
        const QString rightName = sortNames.value(right.id);
        if (leftName.isEmpty() != rightName.isEmpty()) return !leftName.isEmpty();
        if (!leftName.isEmpty()) {
            const int order = names.compare(leftName, rightName);
            if (order != 0) return order < 0;
        } else {
            const auto leftDate = releaseDates.value(left.id);
            const auto rightDate = releaseDates.value(right.id);
            if (leftDate != rightDate) return leftDate > rightDate;
        }
        return left.id < right.id;
    });
    // 在线清单返回后会补扫一次本地实例。显示数据相同时保留已经上屏的条目和视口。
    if (!background || managementParts != m_instancePageParts || managementRows != m_instancePageRows) {
        m_instancePageParts = std::move(managementParts);
        m_instancePageRows = std::move(managementRows);
        rebuildInstanceTree();
    }

    // 占位文案随上下文变。**两个串都必须非空**：空占位文案会让 QComboBox 在往空
    // 模型里插第一批数据时静默选中第 0 项（qcombobox.cpp:1753-1759）—— 当前实例挑谁
    // 只由下面 resolveCurrentInstance() 那一步定，不能让 Qt 顺手替它定。
    //
    // 占位文案必须按 launchable 重设：写死成"暂无已安装版本"的话，灌完数据后
    // 明明装了好几个版本，画面上却说着一个都没有。
    // 判据同样用 launchable："一个能启动的都没有"才是"暂无已安装版本"（唯一那个正在
    // 装的时候，下拉框里确实一个都挑不了，那时候说"请选择一个版本"是句空话）。
    combo->setPlaceholderText(launchable.isEmpty() ? MainWindowUI::noInstalledVersionPlaceholder()
                                                   : MainWindowUI::chooseVersionPlaceholder());

    // 有实例必有当前实例：fillVersionCombo() 只保住原来那一个，没保住（被删了、刚启动、
    // 刚从零个装出第一个）就按规则挑一个。底栏、实例树和离线皮肤仍接收选中信号。
    // wtfmlAutoPick 让 ConnectionsController 跳过记忆手选项和重建主页，清单就绪后再统一刷新主页。
    // 顺延只是"它暂时不在"时的替身：被挤掉的那一个（修复期间被滤掉、目录一时读不到）回来了，
    // 而用户这期间没手选过别的（手选会清掉 wtfmlDisplacedId，见 ConnectionsController），就换回它。
    const auto autoPick = [combo](const QString &id) {
        combo->setProperty("wtfmlAutoPick", true);
        combo->setCurrentIndex(combo->findData(id));
        combo->setProperty("wtfmlAutoPick", false);
    };
    const QString displaced = combo->property("wtfmlDisplacedId").toString();
    if (!displaced.isEmpty() && combo->findData(displaced) >= 0) {
        combo->setProperty("wtfmlDisplacedId", QVariant());
        if (selectedVersionId(combo) != displaced) autoPick(displaced);
    } else if (combo->currentIndex() < 0 && combo->count() > 0) {
        QStringList ids;
        ids.reserve(combo->count());
        for (int row = 0; row < combo->count(); ++row) {
            ids.append(combo->itemData(row).toString());
        }
        const QString picked =
            resolveCurrentInstance(ids, previousCurrent, previousIndex,
                                   m_settings->lastLaunchedVersion(), m_settings->lastSelectedVersion());
        // 只记第一个被挤掉的：替身自己再被挤掉时，要等回来的还是最初那一个。
        if (!previousCurrent.isEmpty() && displaced.isEmpty()) {
            combo->setProperty("wtfmlDisplacedId", previousCurrent);
        }
        autoPick(picked);
    }

    // 刷完必须手动同步按钮文字和 tooltip：上面 fillVersionCombo() 里套了
    // QSignalBlocker，重灌过程不会发信号，光靠 connect 那条接不到。
    updateStartButtonText();
    const qint64 elapsedMs = refreshTimer.elapsed();
    if (elapsedMs >= 250) {
        qInfo() << "refreshInstalledVersions:" << elapsedMs << "ms for" << installed.size()
                << "installed versions";
    }

    // 服务端 JAR 清单读取需要启动归档读取进程。当前留在客户端时，由切到服务端模式的入口扫描。
    if (!background && m_instanceMode == MainWindowUI::InstanceMode::Server) refreshServerList();
    // 「预设」那一页的两个实例下拉框跟着这份清单走（页面还没建出来时它自己什么都不做，
    // 建过之后按 id 保留当前选择）。**不能只在切到「预设」那一档时灌**：用户切到别的
    // 顶栏页之后后台装好了一份实例，再切回来时模式行还停在「预设」上，`open()` 不会被
    // 叫到 —— 下拉框里就少那一份，用户以为没装上。
    updateHomeRecent();

    // 实例清单变了（装完 / 补完 / 换游戏目录）：智能体右上角那颗胶囊按新清单重画一次，
    // 免得它停在「已绑定」而实例工具那边已经改口（见 AgentController::updateInstanceChip()）。
    if (m_agentController != nullptr) m_agentController->homeInstanceChanged();
}

InstanceFilter::Query MainWindow::instanceFilterQuery() const {
    InstanceFilter::Query query;
    if (const QLineEdit *search = m_ui->getInstanceSearchEdit()) {
        query.text = search->text();
    }
    // 类型按钮互斥，最近运行单独读取。
    const auto checked = [this](MainWindowUI::InstanceFilterButton which) {
        const QPushButton *button = m_ui->getInstanceFilterButton(which);
        return button != nullptr && button->isChecked();
    };
    if (checked(MainWindowUI::InstanceFilterButton::Modpack)) {
        query.kind = InstanceFilter::Kind::Modpack;
    } else if (checked(MainWindowUI::InstanceFilterButton::Vanilla)) {
        query.kind = InstanceFilter::Kind::Vanilla;
    } else if (checked(MainWindowUI::InstanceFilterButton::Modded)) {
        query.kind = InstanceFilter::Kind::Modded;
    }
    query.recentOnly = checked(MainWindowUI::InstanceFilterButton::Recent);
    return query;
}

InstanceFilter::Facts MainWindow::instanceFilterFacts(const VersionDisplayParts &part) const {
    InstanceFilter::Facts facts;
    // 加载器名 / 版本照旧走 `instanceLoaderName()`（= `InstancePagesController::loaderName()`）：
    // 它对 meta 那一格为空的情况会回扣版本 json —— 就算调用方递进来的 `part` 只读到了 meta
    // （PCL / HMCL 合并出来的实例加载器只写在版本 json 的 `libraries` 里），「模组」那一档
    // 也筛得出这种实例，搜「fabric」也搜得到。
    QString loaderVersion;
    const QString loaderName = instanceLoaderName(part, m_versionManager, &loaderVersion);
    const auto row = m_instancePageRows.constFind(part.id);
    facts.texts = row != m_instancePageRows.constEnd()
                      ? row->searchTexts
                      : InstanceFilter::textsFor(part, loaderName, loaderVersion,
                                                 m_versionManager->instanceDisplayGameVersion(part.id));
    facts.hasLoader = !loaderName.isEmpty();
    facts.isModpack = part.isModpack;
    // 「最近运行」认的是启动账本（`wtfml.history`，跨游戏文件夹共用）。账本只留最近
    // 二十来条 ⇒ 很久没玩过的实例会从这一档里掉出去，口径写在那一颗的 tooltip 里。
    for (const LaunchHistory::Record &record : m_launchHistory->records()) {
        if (record.instanceId == part.id) {
            facts.recent = true;
            break;
        }
    }
    return facts;
}

void MainWindow::rebuildInstanceTree() {
    QTreeWidget *tree = m_ui->getInstanceList();
    const QList<VersionDisplayParts> parts = m_instancePageParts;
    // 「管理页右侧每次打开都在最底下」：下面 syncTreeToCombo() 选中的是当前实例，Qt 会
    // 滚到它那儿；开机那一趟树还藏着，这一滚被攒到第一次显示、排完版才补，用户看到的就
    // 永远是列表底部。记下重建前的位置，等排版真结束再放回去（见 restoreTreeScroll()）。
    const int keepTreeScroll = tree->verticalScrollBar()->value();

    // ---- ① 筛：过不了的实例**根本不进桶**（不是"画好了再藏起来"）----
    //
    // 这一页不需要"画好了再手工隐藏行"：这棵树**每次都是整个重建的**（fillInstanceTree
    // 里第一句就是 tree->clear()），要少画几行只有一个正当办法 —— 不建它。
    const InstanceFilter::Query query = instanceFilterQuery();
    const bool filtering = query.isActive();
    QList<VersionDisplayParts> shown;
    shown.reserve(parts.size());
    for (const VersionDisplayParts &part : parts) {
        if (filtering && !InstanceFilter::matches(query, instanceFilterFacts(part))) {
            continue;
        }
        shown.append(part);
    }

    // ---- ② 按分组摆（归属照旧由 homeGroupIdOf() 答，筛子一个字都不改它）----
    //
    // 归属键走 instanceKey()（稳定 id，没有就退回目录名）。
    //
    // NOTE: 每个实例这里要读两次 wtfml.meta（上面 displayParts() 一次、这里 instanceId()
    // 一次）。两者不合并：把 instanceId 塞进 VersionDisplayParts 会让"显示名怎么拼"和
    // "归属怎么认"纠缠在一起，那是个纯显示用的结构。第二次读现在不再开文件 ——
    // `VersionManager::readVersionMeta()` 按"在不在 / 修改时刻 / 字节数"缓存了读回来的
    // 那一份，这里是一次 stat（见那边 `m_metaCache` 那段）。
    const QList<InstanceGroupStore::Group> groups = m_groupStore->groups();
    QList<InstanceGroupBucket> buckets;
    QHash<QString, int> bucketOfGroup;
    const QSet<QString> knownGroupIds = knownGroupIdsOf(m_groupStore);
    for (const InstanceGroupStore::Group &group : groups) {
        InstanceGroupBucket bucket;
        bucket.groupId = group.id;
        bucket.name = group.name;
        // 筛着的时候**每一组都摆成展开的**（「清空搜索恢复原展开状态」前半句）。
        // 不这么做的话，命中条目躲在收起来的组里 = 用户看着像"搜不到"。那个展开状态
        // **不落盘**（下面灌树只管画，写盘那条路在 onInstanceTreeActivated 里、被
        // `filtering` 挡着），所以清空之后各组回到 wtfml.folders 里记着的样子。
        bucket.expanded = filtering ? true : group.expanded;
        bucketOfGroup.insert(group.id, buckets.size());
        buckets.append(bucket);
    }
    const QString pinnedGroupId = m_groupStore->pinnedGroupId();
    QSet<QString> pinnedInstanceIds;
    QList<VersionDisplayParts> ungrouped;
    for (const VersionDisplayParts &part : shown) {
        const QString key = instanceKey(part.id);
        const QString homeId = homeGroupIdOf(m_groupStore, key, part, m_versionManager,
                                             knownGroupIds);
        const auto found = bucketOfGroup.constFind(homeId);
        if (found != bucketOfGroup.constEnd()) {
            buckets[found.value()].parts.append(part);
        } else {
            ungrouped.append(part);
        }

        // 两边都显示：置顶着的那一个在置顶组里**再摆一条同名
        // 的**，老家那一条从头到尾不动。取消置顶就是把这一条去掉。
        if (pinnedGroupId.isEmpty() || !m_groupStore->isPinned(key)) {
            continue;
        }
        pinnedInstanceIds.insert(part.id);
        if (homeId == pinnedGroupId) {
            continue;
        }
        const auto pinnedBucket = bucketOfGroup.constFind(pinnedGroupId);
        if (pinnedBucket != bucketOfGroup.constEnd()) {
            buckets[pinnedBucket.value()].parts.append(part);
        }
    }
    if (groups.isEmpty()) {
        // 一个真实分组都没有：平铺，一个组头都不插。
        buckets.clear();
        InstanceGroupBucket all;
        all.parts = shown;
        buckets.append(all);
    } else {
        InstanceGroupBucket rest;
        rest.name = MainWindowUI::ungroupedGroupText();
        rest.parts = ungrouped;
        buckets.append(rest);
    }
    QHash<QString, QIcon> marks;
    marks.reserve(shown.size());
    for (const VersionDisplayParts &part : shown) marks.insert(part.id, QIcon(m_instancePageRows.value(part.id).mark));
    fillInstanceTree(tree, buckets, marks, pinnedGroupId, pinnedInstanceIds);
    const auto completedPlayTimes = m_launchHistory->completedPlayTimes();
    const QSet<QString> runningIds = runningVersionIds();
    auto startingIds = m_gameSessionController->startingVersionIds();
    startingIds.insert(m_launchController->startingVersionId());
    for (QTreeWidgetItemIterator it(tree); *it != nullptr; ++it) {
        // 列表行第二行与行尾（ListRowDelegate）：游戏版本 / 加载器。
        const QString id = instanceIdOf(*it);
        const auto row = m_instancePageRows.constFind(id);
        if (row != m_instancePageRows.constEnd()) {
            const auto playTime = completedPlayTimes.value(m_versionManager->instanceId(id));
            applyInstanceListRow(*it, id, row->text, playTime, runningIds.contains(id),
                                 m_fileOperationOccupancy.contains(id), startingIds.contains(id));
            (*it)->setData(0, ListRowDelegate::MetaRole, row->loaderLabel);
            (*it)->setData(0, ListRowDelegate::CoverRole, QIcon(row->cover));
            (*it)->setData(0, ListRowDelegate::MetaIconRole, QIcon(row->metaMark));
        }
    }
    syncTreeToCombo(m_ui->getInstalledVersionCombo(), tree);
    restoreTreeScroll(tree, keepTreeScroll);

    // ---- ③ 顶上那行说明：这一份文件夹里有几个实例（筛着的时候再说一句筛出来几个）----
    //
    // 数字与管理树一致：包含暂时文件操作中的已安装实例，不含尚在安装的新实例。这一行是
    // 实例页顶上那句"这里有几个实例"，和树里数得出来的行数必须是同一个数 —— 报
    // installed.size() 的话，正在装的那一个会让这句话比树上多一个，看着像漏画了。
    // 筛着的时候两个数**都要**：只报筛出来的那个数，用户会以为自己的实例没了。
    const QString root = AppPaths::minecraftDir();
    QString folderText = QDir::toNativeSeparators(root);
    if (!QDir(root).exists()) {
        folderText += tr("（目录已丢失）");
    } else {
        folderText += filtering
                          ? tr("（%1 个实例，筛出 %2 个）").arg(parts.size()).arg(shown.size())
                          : tr("（%1 个实例）").arg(parts.size());
    }
    m_ui->setInstanceFolderText(folderText);

    // ---- ④ 一条都没剩下时那一句话 ----
    //
    // 只在**真筛过**的时候露：不筛时树是空的（一个实例都没有）是另一件事，那句话由上面
    // 那行说明（「（0 个实例）」）去说 —— 混成一句的话，一个装着 60 个实例、只是还没扫完
    // 或者盘不在的用户会看见"没有符合筛选条件的实例"。
    if (QLabel *noMatch = m_ui->getInstanceNoMatchLabel()) {
        noMatch->setVisible(filtering && shown.isEmpty());
    }
    // 没在筛、盘上那个文件夹也在、就是一个实例都没有：给一句下一步去哪。
    if (QLabel *empty = m_ui->getInstanceEmptyLabel()) {
        // 空态是整块（插画 + 标题 + 引导 + 按钮）：标签跟着容器开关，列表与筛选行让位。
        const bool showEmpty = !filtering && parts.isEmpty() && QDir(root).exists();
        empty->setVisible(showEmpty);
        empty->parentWidget()->setVisible(showEmpty);
        tree->setVisible(!showEmpty);
        if (QWidget *filters = m_ui->getInstanceFilterRow()) filters->setVisible(!showEmpty);
    }
}

QSet<QString> MainWindow::runningVersionIds() const {
    QSet<QString> ids;
    const QList<LauncherManager::GameSession> games = m_launcherManager->runningGames();
    for (const LauncherManager::GameSession &game : games) {
        // 同一个实例多开：这里天然去重（QSet），而"它在跑"这件事本来就只要一个是。
        ids.insert(game.versionId);
    }
    return ids;
}

void MainWindow::updateInstanceTreeRunState() {
    QTreeWidget *tree = m_ui->getInstanceList();
    // 挡信号：改的是文字，不该被当成"用户在树里点了什么"（树上的点击会同步到下拉框）。
    const QSignalBlocker blocker(tree);
    const auto completedPlayTimes = m_launchHistory->completedPlayTimes();
    const QSet<QString> runningIds = runningVersionIds();
    auto startingIds = m_gameSessionController->startingVersionIds();
    startingIds.insert(m_launchController->startingVersionId());
    QTreeWidgetItemIterator it(tree);
    while (*it != nullptr) {
        const QString id = instanceIdOf(*it);
        if (!id.isEmpty()) {
            const auto playTime = completedPlayTimes.value(m_versionManager->instanceId(id));
            applyInstanceListRow(*it, id, m_instancePageRows.value(id).text, playTime,
                                 runningIds.contains(id), m_fileOperationOccupancy.contains(id), startingIds.contains(id));
        }
        ++it;
    }
}

void MainWindow::updateStartButtonText() {
    // 按钮文字分两行，第二行显示当前选中的版本，"点下去会启动哪个"不用再回头
    // 看上面的下拉框。名字可能很长（26.2-snapshot-1，或"我的整合包-1.20.1-Forge"），
    // 交给 QPushButton 自己按宽度决定换不换行，这里只保证第一行永远是"启动游戏"。
    QComboBox *combo = m_ui->getInstalledVersionCombo();
    const QString shown =
        combo->currentIndex() < 0 ? tr("未选择版本") : combo->currentText();
    m_ui->getStartButton()->setText(tr("启动游戏\n%1").arg(shown));

    // 下拉框的 tooltip 挂**裸 id**，不是显示名。两个理由：
    // 1. 下拉框设了 minimumContentsLength(12)，长显示名会被省略号截断；
    // 2. 更要紧的是，id 在界面上**任何开关组合下都不会出现** —— 显示名那边参与
    // 拼装的"实际版本"是 parts.realVersion（为空才退化成 id），所以只要
    // wtfml.meta 里写了 realVersion，目录名就彻底从界面上消失了。而它才是真正
    // 进 --version 和文件路径的那个值。用户要排查"怎么启动错了版本"时，
    // 悬停是唯一能看到它的地方。
    // tooltip 必须走这条函数（而不是在 refreshInstalledVersions 里直接设），因为
    // fillVersionCombo() 套了 QSignalBlocker，刷新路径只能靠这一处收尾。
    const QString id = selectedVersionId(combo);
    combo->setToolTip(id.isEmpty() ? QString() : tr("版本目录名：%1").arg(id));
}

void MainWindow::refreshAvailableVersions() {
    // 只填树里那几条（开头是「最新版本」那一组 + 那四条分类）：它们唯一的数据源
    // 就是在线的版本清单（和已安装那一摊完全不相干 —— 清单为空时也不许退回显示本地
    // 已安装版本：两个数据源混在一张列表里，用户分不清点下去到底是启动还是下载）。
    // 四堆怎么分是 VersionManager 的事（它那边只有 VersionCategory 一处判据，含那张写死的
    // 愚人节版名单），"最新的两条是哪两条"同样是它的事（latestVersions()）。
    //
    // 条目文本就是**版本号本身**：在线清单 900+ 条逐条去读 wtfml.meta 是不可接受的
    // I/O，而且那些版本压根还没下载、磁盘上没有元数据可读。
    const QList<VersionManager::VersionChannel> channels =
        m_versionManager->availableVersionChannels();

    // 重灌之前记住"哪些分类是展开的"、"当前选中的是哪一条" —— 清单刷新（每次启动
    // 一次，拉回来还会再刷一次）不该把用户正在看的那一摊收起来。
    QTreeWidget *tree = m_ui->getVersionTree();
    QSet<QString> expandedKeys;
    QString selectedVersion;
    // 展开状态**逐个顶层条目读**，不区分"有没有选中项"。
    // NOTE: 不能写成 if/else 只记"选中项所在的那个分类"：那样同时展开着"正式版"和
    // "快照"、并且在正式版里点过一个版本号之后，下次重灌会把快照那条收起来
    // —— 而清单刷新（启动时那一次、以及拉回来之后那一次）本来就不该动用户
    // 看的那一摊。展开状态和选中项是两件互不相干的事，得分别记。
    for (int i = 0; i < tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *top = tree->topLevelItem(i);
        if (top->isExpanded()) {
            expandedKeys.insert(
                top->data(MainWindowUI::versionTreeKeyColumn(), Qt::UserRole).toString());
        }
    }
    if (QTreeWidgetItem *current = tree->currentItem()) {
        if (QTreeWidgetItem *parent = current->parent()) {
            // 选中的是某个分类下的版本号。这个分类必须保住展开 —— 否则重灌之后选中
            // 的那条藏在收起来的分类里，用户看到的像是"选中的版本丢了"。
            expandedKeys.insert(
                parent->data(MainWindowUI::versionTreeKeyColumn(), Qt::UserRole).toString());
            selectedVersion =
                current->data(MainWindowUI::versionTreeKeyColumn(), Qt::UserRole).toString();
        }
    }

    // 「最新版本」那一组是**默认展开**的：树最上方放一个「最新版本」类，里面放最新的
    // 正式版和快照。这一格只**摆一次**：用户把它收起来之后，
    // 清单刷新（每次启动那一次、以及拉回来那一次）不该又把它撑开 —— 而"记住哪些分类是展开的"
    // 这笔账上面刚记完，靠的就是这份集合，所以这里直接往里面塞一格，走的是**和用户自己展开
    // 完全一样**的那条路（重灌之后照旧按 isExpanded() 记回来），不是"每一发都强行展开"。
    //
    // NOTE: 为什么需要一个成员来记"摆过一次"：头一发时树是空的 ⇒ expandedKeys 也是空的
    // ⇒ 不加这一格它从一开始就是收着的。而"树是不是空的"这个判据不能当替身 ——
    // refreshAvailableVersions() 之外还有别人能清这棵树（那样用户收起来的东西会被
    // 又撑开一次），用成员就与"谁清了树"无关。
    // 清单没拉回来之前那一发里「最新版本」是空的，Qt 不会把没有子条目的条目记成展开；
    // 那一发不算「摆过」，等里面真有条目的那一发再摆，否则启动后它一直是收着的。
    const QList<VersionManager::LatestVersion> latestEntries = m_versionManager->availableLatestVersions();
    if (!mLatestGroupExpandSeeded && !latestEntries.isEmpty()) {
        expandedKeys.insert(VersionManager::latestGroupKey());
        mLatestGroupExpandSeeded = true;
    }

    const QSignalBlocker blocker(tree);
    const bool updatesEnabled = tree->updatesEnabled();
    tree->setUpdatesEnabled(false);
    tree->clear();

    // 摆在**最上面**：它讲的是"现在最值得装的这两条"，放在四个分类后面等于没摆（那四栏各自
    // 几百条，谁也不会滚到底去看）。它不是第五个分类，所以有几件事刻意和那四条不一样：
    // · 那四条是清单的**全集划分**（一条版本不重不漏地落进某一栏），这一组是**从里面挑
    // 两条出来** —— 同一个版本号在这两处各有一份（它自己那一栏里那条还在）；
    // · 身份不来自 VersionCategory::channelKey()，走 VersionManager::latestGroupKey()
    // （那个键保证和四个分类键两两不同，展开状态那笔账才串不了）；
    // · 里面那两条**只认版本号**（和别处的版本号一样：点一下就是"基于它装"），
    // 所以它前面那个小图标按它**自己属于哪一类**给（正式版草方块 / 快照版覆雪草块）。
    //
    // NOTE: 清单没拉回来时（离线、或者第一发就失败）这一组照旧摆着，只是里面空的 ——
    // 和那四条空分类是同一个规矩（"这一条压根不出现"和"点开是空的"在界面上是两件
    // 很不一样的事，见 availableVersionChannels() 那段）。
    auto *latestTop = new QTreeWidgetItem(tree);
    latestTop->setData(MainWindowUI::versionTreeKeyColumn(), Qt::UserRole,
                       VersionManager::latestGroupKey());
    latestTop->setText(MainWindowUI::versionTreeKeyColumn(), VersionManager::latestGroupText());
    // 分组标题行是开关行，不是能选中的条目：不清掉 ItemIsSelectable 的话，收起分类时
    // Qt 会把选中从被收起的子条目挪到标题行上，标题行就一直亮着。
    latestTop->setFlags(latestTop->flags() & ~Qt::ItemIsSelectable);
    for (const VersionManager::LatestVersion &entry : latestEntries) {
        auto *child = new QTreeWidgetItem(latestTop);
        child->setData(MainWindowUI::versionTreeKeyColumn(), Qt::UserRole, entry.version.id);
        child->setText(MainWindowUI::versionTreeKeyColumn(), entry.version.id);
        child->setData(MainWindowUI::versionTreeKeyColumn(), MainWindowUI::rowSubTextRole(),
                       VersionManager::latestVersionNote(entry));
        const QPixmap mark =
            VersionIcons::versionChannelMark(VersionCategory::channelIndex(entry.channel),
                                             MainWindowUI::versionTreeIconSize());
        if (!mark.isNull()) {
            child->setData(MainWindowUI::versionTreeKeyColumn(), MainWindowUI::rowIconRole(), mark);
        }
    }
    if (expandedKeys.contains(VersionManager::latestGroupKey())) {
        latestTop->setExpanded(true);
    }

    for (const VersionManager::VersionChannel &channel : channels) {
        auto *top = new QTreeWidgetItem(tree);
        top->setFlags(top->flags() & ~Qt::ItemIsSelectable);  // 同「最新版本」那一行
        // 身份在 userData（= 分类键），文字只是给人看的 —— 和左栏那列分类同一个约定。
        top->setData(MainWindowUI::versionTreeKeyColumn(), Qt::UserRole, channel.key);
        top->setText(MainWindowUI::versionTreeKeyColumn(),
                     channel.text.isEmpty() ? channel.key : channel.text);
        // NOTE: 这里**不要**去动 setChildIndicatorPolicy —— 想关掉 Qt 自己那个"左边
        // 一个小三角"的话，那是关错了地方：QTreeModel::hasChildren() 是按这个
        // policy 直接 return false 的（QTreeWidget 源码里那条 switch），于是
        // **整个分类的版本号一条都排不进布局**，树上只剩四条光秃秃的分类、
        // 点开也是空的。真要把左边那个三角去掉，走 rootIsDecorated(false)
        // （见 MainWindowUI 里建树那一段）：它只影响装饰格的绘制，不动
        // "有没有孩子"这件事。
        // 右边那个箭头仍然由 VersionTreeDelegate 画在行最右边，
        // 一个版本都没有的分类它连箭头都不画。
        // 版本号前面那个小图标**按分类**给（快照版用白色覆雪草块，远古版用土块，
        // 愚人节版用幸运方块，原版不变）。分类 → 图标那张表在
        // VersionIcons::versionChannelMark()，这里只把分类的**下标**递过去 —— ui/ 那边
        // 不认 VersionCategory（见 VersionIcons.hpp 那段"纯函数"的说明），所以分类 → 下标
        // 这一步必须走 VersionCategory::channelIndex()，别在这儿另写一个 switch：
        // 写歪了的症状是"快照那一栏前面白草、远古那一栏还是绿草"，不报错、只是难看。
        const QPixmap channelMark =
            VersionIcons::versionChannelMark(VersionCategory::channelIndex(channel.channel),
                                             MainWindowUI::versionTreeIconSize());
        for (const MinecraftVersion &version : channel.versions) {
            auto *child = new QTreeWidgetItem(top);
            child->setData(MainWindowUI::versionTreeKeyColumn(), Qt::UserRole, version.id);
            child->setText(MainWindowUI::versionTreeKeyColumn(), version.id);
            // 版本号下面那行小字：发布时间（精确到日）。清单里没有 / 认不出来的，那行就不画。
            child->setData(MainWindowUI::versionTreeKeyColumn(), MainWindowUI::rowSubTextRole(),
                           releaseDateText(version.releaseTime));
            if (!channelMark.isNull()) {
                child->setData(MainWindowUI::versionTreeKeyColumn(), MainWindowUI::rowIconRole(),
                               channelMark);
            }
        }
        if (expandedKeys.contains(channel.key)) {
            top->setExpanded(true);
        }
        // 把选中那条找回来：**只在四条分类里找，不找「最新版本」那一组**。
        // Why: 同一个版本号在树上有两份（它自己那一栏里一条、最新那一组里可能还有一条），
        // 两个都是真的、点哪个都是"基于它装"。这一搜要是从头开始（「最新版本」现在在
        // 第一条），用户本来在"正式版"里选着的那条**每次刷新都会悄悄跳到最上面那一组**
        // 去 —— 他没动过手，高亮自己跑了。只在分类里找：高亮永远落在用户自己点过的
        // 那一栏里。代价：要是用户当初是从「最新版本」那一组点进去的，
        // 刷新之后高亮会落到它自己那一栏里 —— 那也仍在屏幕上、仍是同一条版本。
        if (!selectedVersion.isEmpty()) {
            for (int i = 0; i < top->childCount(); ++i) {
                if (top->child(i)->data(MainWindowUI::versionTreeKeyColumn(), Qt::UserRole)
                        .toString() == selectedVersion) {
                    tree->setCurrentItem(top->child(i));
                    break;
                }
            }
        }
    }

    m_ui->applyVersionFilter();
    tree->setUpdatesEnabled(updatesEnabled);
}

void MainWindow::openInstallPage(const QString &gameVersion) {
    // 薄壳：这一页的全部状态与摆法在 `InstallPageController`（见那个头文件开头的解释）。
    m_installPage->openPage(gameVersion);
}

void MainWindow::backToVersionTree() {
    m_installPage->backToVersionTree();
}


