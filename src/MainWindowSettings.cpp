/**
 * @file MainWindowSettings.cpp
 * @brief 「设置」选项卡里那一片接线：`applySettingsToUi()` 与各颗 `on…Changed()`。
 *
 * 【为什么单独一个翻译单元】
 *
 * 这一片只认两样东西：`MainWindowUI` 上那些控件，和"改了这个值要落到哪个键上"——
 * 后者逐项归 `LauncherPreferencesController`（启动器行为、下载、游戏窗口）或
 * `ThemeSettingsController`（背景图与配色）。它不碰启动、下载批次、实例树，留在 8000 行的
 * `MainWindow.cpp` 里只会让"改一个开关"变成在整扇窗里翻。类没变，还是 `MainWindow`，
 * 只是实现分在两个 .cpp 里。
 *
 * 【落盘时机逐项不同】
 *
 * 这是这一片最容易做错的地方，所以每一项都在它自己那个函数上面写了"什么时候存"
 * （见 `applySettingsToUi()` 上面那段）。这一段里**不许**把几项攒起来一起写 ——
 * 攒起来就要另存一份"改过没有"的状态，而那一份状态迟早和界面对不上。
 */

#include "MainWindow.hpp"
#include "util/RegionPolicy.hpp"
#include "controllers/DailyQuoteController.hpp"

#include "../ui/InlineMessage.hpp"
#include "../ui/OverlayHost.hpp"
#include "../ui/StoragePage.hpp"
#include "../ui/Theme.hpp"
#include "../ui/UiLanguage.hpp"
#include "auth/SkinApi.hpp"
#include "controllers/AgentController.hpp"
#include "controllers/BackupController.hpp"
#include "controllers/JavaSettingsController.hpp"
#include "controllers/LaunchController.hpp"
#include "controllers/LauncherPreferencesController.hpp"
#include "controllers/MultiplayerController.hpp"
#include "controllers/MainWindowViewData.hpp"
#include "controllers/PresetController.hpp"
#include "controllers/ThemeSettingsController.hpp"
#include "manage/FolderManager.hpp"
#include "manage/BackupFiles.hpp"
#include "manage/PlayerSkinStore.hpp"
#include "manage/VersionManager.hpp"
#include "operations/LauncherCacheJanitor.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "settings/LauncherSettings.hpp"
#include "update/LauncherUpdater.hpp"
#include "util/AppPaths.hpp"
#include "util/DirectorySessionLock.hpp"
#include "util/IsolatedProfile.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonObject>
#include <QProcess>
#include <QLocale>
#include <QRegularExpression>
#include <QSettings>
#include <QSignalBlocker>
#include <QtConcurrent/QtConcurrentRun>

#include <memory>

using namespace MainWindowViewData;

// ======================================================================
// 「设置」选项卡
// ======================================================================
//
// 分工：MainWindowUI 只把控件搭出来（含"选项名称在左、控件在右"的两列布局），值和
// 持久化全在这一层。枚举 → 文案的映射也在这里 —— 界面层不该为了画一个下拉框去
// include src/settings，而 tr() 的文案本来就该和业务逻辑待在一起。
//
// 落盘时机逐项不同，这是这块最容易做错的地方，所以每一项都在自己的函数里说清楚：
// Java / 内存 / 启动后 / 下载源 / 游戏窗口 —— 改完立刻存
// JVM 参数 —— 点「应用」才存（那是直接进命令行的东西，不能存半条）

/// 「同时最多下几个」那颗下拉框里每一行的文字。
///
/// 档位表（6/12/24/48、上下限、越界怎么办）在 `DownloadConcurrency.hpp` —— 那里是唯一出处；
/// 这里只有**这一层的文字**（和枚举 → 文案那些一样，界面层不该为了画一个下拉框去 include
/// src/ 的东西）。默认那一档多两个字：「（默认）」标的是**出厂**那一档，不跟着用户当前选谁走
/// —— 它的用处是"我不知道该选哪个"，所以不写的话这一格就没有那个可以照抄的答案。
static QString downloadConcurrencyChoiceText(int value) {
    if (value == DownloadConcurrency::kDefault) {
        return QObject::tr("%1 个（默认）").arg(value);
    }
    return QObject::tr("%1 个").arg(value);
}

/// 「下载速度上限」那颗下拉框里每一行的文字。
///
/// 档位表在 `DownloadSpeedLimit.hpp`（字节/秒，**唯一出处**）；这里只有这一层的文字。
/// 0 那一档写「不限」而不是「0 B/s」—— 用户读的是"限没限速"，不是那个数。
static QString downloadSpeedLimitChoiceText(qint64 bytesPerSecond) {
    if (bytesPerSecond <= 0) {
        return QObject::tr("不限");
    }
    if (bytesPerSecond >= 1024 * 1024) {
        return QObject::tr("%1 MB/s").arg(QLocale().toString(
            double(bytesPerSecond) / (1024.0 * 1024.0), 'g', 3));
    }
    return QObject::tr("%1 KB/s").arg(bytesPerSecond / 1024);
}

/// 「代理」那颗下拉框里每一行的文字。
///
/// 三档的语义在 `DownloadProxy.hpp`（唯一出处）；这里只有这一层的文字。
static QString downloadProxyChoiceText(DownloadProxy::Mode mode) {
    switch (mode) {
    case DownloadProxy::Mode::Direct:
        return QObject::tr("直连（不走代理）");
    case DownloadProxy::Mode::Manual:
        return QObject::tr("手动指定");
    case DownloadProxy::Mode::System:
        break;
    }
    return QObject::tr("跟随系统");
}

void MainWindow::applySettingsToUi() {
    // 测试地址覆盖（**产品永远是空串**）：必须在第一次 fetchAvailableVersions() / 皮肤
    // 刷新之前落到数据层，否则那一发已经打到官方地址上了。
    m_versionManager->setVersionManifestUrlOverride(m_settings->versionManifestUrlOverride());
    // 外观请求会带上内存里有效的 Minecraft 令牌。只有验证程序可以从配置注入本机夹具。
    if (QCoreApplication::instance()->property("wtfml.testLegacyLauncherPaths").toBool()) {
        PlayerSkinStore::setEndpointOverrides(m_settings->sessionServerBaseOverride(),
                                              m_settings->textureBaseOverride());
        SkinApi::setBaseUrlOverride(m_settings->minecraftServicesBaseOverride());
    }
    // 灌值时把信号全挡上：下面这些控件现在反映的是**盘上的值**，不是用户改的。
    // 不挡的话每条 currentIndexChanged/valueChanged 都会触发一遍"保存"，白写几次盘，
    // 更要紧的是那几条槽里还夹着真动作（改「窗口模式」会顺手灰/亮那一行）。
    const QSignalBlocker blockBehaviour(m_ui->getLauncherBehaviourCombo());
    const QSignalBlocker blockSource(m_ui->getDownloadSourceCombo());
    const QSignalBlocker blockConcurrency(m_ui->getDownloadConcurrencyCombo());
    const QSignalBlocker blockSpeedLimit(m_ui->getDownloadSpeedLimitCombo());
    const QSignalBlocker blockProxyMode(m_ui->getDownloadProxyCombo());
    const QSignalBlocker blockProxyManual(m_ui->getDownloadProxyManualEdit());
    const QSignalBlocker blockDirectTextures(m_ui->getDirectTexturesCheck());
    const QSignalBlocker blockLogMode(m_ui->getGameLogWindowModeCombo());
    const QSignalBlocker blockConsoleStyle(m_ui->getServerConsoleStyleCombo());
    const QSignalBlocker blockConsoleBehavior(m_ui->getServerConsoleBehaviorCombo());
    const QSignalBlocker blockDailyQuote(m_ui->getDailyQuoteCheck());
    const QSignalBlocker blockWarnDuplicate(m_ui->getWarnDuplicateLaunchCheck());
    const QSignalBlocker blockWarnWorldLoss(m_ui->getWarnWorldLossCheck());
    const QSignalBlocker blockDownloadInto(
        m_ui->getDownloadAutoIntoInstanceCheck());
    const QSignalBlocker blockWarnDeps(m_ui->getWarnMissingDependenciesCheck());
    const QSignalBlocker blockPriority(m_ui->getProcessPriorityCombo());
    const QSignalBlocker blockGc(m_ui->getGarbageCollectorCombo());
    const QSignalBlocker blockWindowMode(m_ui->getGameWindowModeCombo());
    const QSignalBlocker blockWindowWidth(m_ui->getGameWindowWidthSpin());
    const QSignalBlocker blockWindowHeight(m_ui->getGameWindowHeightSpin());

    updateJavaPathLabel();
    // 提醒总闸。挡信号：这是"把值画出来"，不挡的话 setChecked 会触发
    // onJavaWarnMismatchChanged() 又回头落一次盘。
    {
        const QSignalBlocker blockWarn(m_ui->getJavaWarnMismatchCheck());
        m_ui->getJavaWarnMismatchCheck()->setChecked(m_javaSettings->warnVersionMismatch());
    }

    refreshMemoryUi();

    // ---------- 启动后 ----------
    // 枚举值存在 itemData 里，文案是这里的 tr()。两边的对应关系只在这四行里。
    QComboBox *behaviourCombo = m_ui->getLauncherBehaviourCombo();
    behaviourCombo->addItem(tr("不变"), int(LauncherBehaviour::Unchanged));
    behaviourCombo->addItem(tr("最小化启动器"), int(LauncherBehaviour::Minimize));
    behaviourCombo->addItem(tr("隐藏启动器"), int(LauncherBehaviour::Close));
    behaviourCombo->addItem(tr("隐藏启动器，游戏退出后自动恢复"),
                            int(LauncherBehaviour::CloseAndRestore));
    selectByEnumData(behaviourCombo, m_settings->launcherBehaviour());

    // ---------- JVM 参数 ----------
    QComboBox *gcCombo = m_ui->getGarbageCollectorCombo();
    gcCombo->clear();
    gcCombo->addItem(tr("G1GC（默认）"), QStringLiteral("g1"));
    gcCombo->addItem(tr("ZGC"), QStringLiteral("zgc"));
    gcCombo->addItem(tr("ShenandoahGC"), QStringLiteral("shenandoah"));
    gcCombo->addItem(tr("ParallelGC"), QStringLiteral("parallel"));
    gcCombo->addItem(tr("SerialGC"), QStringLiteral("serial"));
    gcCombo->addItem(tr("由 JVM 决定"), QStringLiteral("default"));
    {
        const int index = gcCombo->findData(m_javaSettings->garbageCollector());
        gcCombo->setCurrentIndex(index >= 0 ? index : 0);
    }
    m_ui->getExtraJvmArgsEdit()->setPlainText(m_javaSettings->extraJvmArgs());
    // 启动包装器：**挡信号**再灌。这一格是"失焦即存"，灌值不算用户改的 —— 不挡的话
    // 打开设置页本身就等于替用户写一次盘（同一条规矩见别的灌值处）。
    if (QLineEdit *wrapper = m_ui->getLaunchWrapperEdit()) {
        const QSignalBlocker blockWrapper(wrapper);
        wrapper->setText(m_settings->launchWrapper());
    }

    // ---------- 外观 ----------
    // NOTE: 条上那行字不归设置管（UI 问题 #3）：它固定是商标 `TitleBar::defaultBrandText()`。

    // ---------- 启动时打开（完整界面 / HUD）----------
    {
        QComboBox *startupCombo = m_ui->getStartupViewCombo();
        const QSignalBlocker blockStartup(startupCombo);
        const int index = startupCombo->findData(LauncherSettings::startupViewKey(m_settings->startupView()));
        if (index >= 0) startupCombo->setCurrentIndex(index);
    }

    // ---------- 界面语言 ----------
    // 三个选项在 MainWindowUI 里就摆好了（itemData 是记号 `system` / `zh_CN` / `en`）；
    // 这里只把盘上那一档选上。挡信号：不挡会当成用户改了、弹一次「重启后生效」。
    {
        const QSignalBlocker blockLanguage(m_ui->getLanguageCombo());
        const int index = m_ui->getLanguageCombo()->findData(m_settings->language());
        if (index >= 0) m_ui->getLanguageCombo()->setCurrentIndex(index);
    }

    // 主题和背景图都来自 Theme::current()。refresh() 末尾已同步背景图控件，只刷一遍。
    // NOTE: 这一句**必须**排在 `Theme::setSpec(Theme::load())` 之后（那一步在 src/main.cpp
    // 里、比 MainWindow 构造还早），不然画出来的是出厂那一份。
    refreshThemeControls();

    // ---------- 启动选项 ----------
    {
        QComboBox *logModeCombo = m_ui->getGameLogWindowModeCombo();
        logModeCombo->clear();
        logModeCombo->addItem(tr("不显示日志窗口"), int(GameLogWindowMode::Hidden));
        logModeCombo->addItem(tr("显示，游戏正常退出后自动关闭"),
                              int(GameLogWindowMode::AutoCloseOnExit));
        logModeCombo->addItem(tr("显示，保持打开"), int(GameLogWindowMode::KeepOpen));
        selectByEnumData(logModeCombo, m_settings->gameLogWindowMode());

        QComboBox *styleCombo = m_ui->getServerConsoleStyleCombo();
        styleCombo->clear();
#ifdef Q_OS_WIN
        styleCombo->addItem(tr("使用系统原生控制台"), int(ServerConsoleStyle::SystemNative));
#endif
        styleCombo->addItem(tr("使用启动器内置控制台"), int(ServerConsoleStyle::LauncherBuiltin));
        selectByEnumData(styleCombo, m_settings->serverConsoleStyle());

        QComboBox *behaviorCombo = m_ui->getServerConsoleBehaviorCombo();
        behaviorCombo->clear();
        behaviorCombo->addItem(tr("启动服务端时自动打开，停止时自动关闭"),
                               int(ServerConsoleBehavior::AutoOpenAndClose));
        behaviorCombo->addItem(tr("手动打开和关闭"), int(ServerConsoleBehavior::Manual));
        behaviorCombo->addItem(tr("启动服务端时自动打开，手动关闭"),
                               int(ServerConsoleBehavior::AutoOpenManualClose));
        selectByEnumData(behaviorCombo, m_settings->serverConsoleBehavior());
    }
    m_ui->getDailyQuoteCheck()->setChecked(m_settings->dailyQuote());
    // 两条启动提醒（上面那两个 blocker 已经挡上了）。这里**不能**顺手把值抄成
    // "界面 = 盘上"以外的任何默认：默认开这件事只有 LauncherSettings 一处出处。
    m_ui->getWarnDuplicateLaunchCheck()->setChecked(m_settings->warnDuplicateLaunch());
    m_ui->getWarnWorldLossCheck()->setChecked(m_settings->warnWorldLoss());
    // 优先级：枚举值存在 itemData 里，文案是这里的 tr()。五档一一对应 ProcessPriority，
    // 顺序也按枚举来（Low → High）—— 界面从上往下就是"越来越抢 CPU"。
    QComboBox *priorityCombo = m_ui->getProcessPriorityCombo();
    priorityCombo->addItem(tr("低（仅在系统空闲时运行）"), int(ProcessPriority::Low));
    priorityCombo->addItem(tr("低于正常"), int(ProcessPriority::BelowNormal));
    priorityCombo->addItem(tr("正常（默认）"), int(ProcessPriority::Normal));
    priorityCombo->addItem(tr("高于正常"), int(ProcessPriority::AboveNormal));
    priorityCombo->addItem(tr("高"), int(ProcessPriority::High));
    selectByEnumData(priorityCombo, m_settings->processPriority());
    // 窗口模式：同样把枚举值存在 itemData 里。三档的顺序就是"窗口从花到满" ——
    // 和 ProcessPriority 那条一样，界面从上往下读就是越来越满。
    // NOTE: 文案里点明了各档"下面那个窗口大小还管不管用"，因为「最大化」那一档不吃它
    // （原版没有最大化参数，是照屏幕工作区算的，见 GameWindowSettings.hpp）。
    QComboBox *windowModeCombo = m_ui->getGameWindowModeCombo();
    windowModeCombo->clear();
    windowModeCombo->addItem(tr("窗口"),
                             int(GameWindowMode::Windowed));
    windowModeCombo->addItem(tr("最大化"),
                             int(GameWindowMode::Maximized));
    windowModeCombo->addItem(tr("全屏"), int(GameWindowMode::Fullscreen));
    selectByEnumData(windowModeCombo, m_settings->gameWindowMode());
    // 窗口大小：两个框各自 setValue（信号已经被上面那两个 blocker 挡上了）。
    m_ui->getGameWindowWidthSpin()->setValue(m_settings->gameWindowWidth());
    m_ui->getGameWindowHeightSpin()->setValue(m_settings->gameWindowHeight());
    // 灌完模式那一格要把"窗口大小"那一行按档位灰/亮一次 —— 上面那次 selectByEnumData()
    // 也挡了信号（走不到槽里），所以这一下不能省，否则盘上存着「最大化」时，
    // 下面两个框会亮着一个"其实不生效"的值。
    updateGameWindowSizeEnabled();

    // ---------- 下载源 ----------
    QComboBox *sourceCombo = m_ui->getDownloadSourceCombo();
    if (RegionPolicy::restricted()) {
        sourceCombo->addItem(tr("仅官方源"), int(DownloadSource::Official));
        sourceCombo->setEnabled(false);
    } else {
        sourceCombo->addItem(tr("优先官方源"), int(DownloadSource::Official));
        sourceCombo->addItem(tr("优先国内源"), int(DownloadSource::Mirror));
    }
    selectByEnumData(sourceCombo, m_settings->downloadSource());

    // ---------- 「同时最多下几个」 ----------
    // 四档那个表在 DownloadConcurrency.hpp（**唯一出处**）；这里的文字只能在这一层写
    // （ui/ 不许 include src/，所以档位值由这里灌成 itemData，和下载源、窗口模式同一形状）。
    QComboBox *concurrencyCombo = m_ui->getDownloadConcurrencyCombo();
    const QList<int> presets = DownloadConcurrency::presets();
    for (int value : presets) {
        concurrencyCombo->addItem(downloadConcurrencyChoiceText(value), value);
    }
    {
        const int concurrency = m_settings->downloadConcurrency();
        // 盘上是个**表外的、但落在合法区间里的**数（手改过配置）时补一格 —— 不补的话下拉框
        // 会指着一个"不是盘上那个值"的档，界面就在撒谎（而这一格正好是"用户以为自己调过"）。
        if (!presets.contains(concurrency)) {
            concurrencyCombo->addItem(tr("%1 个（自定义）").arg(concurrency), concurrency);
        }
        selectByEnumData(concurrencyCombo, concurrency);
    }

    // ---------- 「下载速度上限」 ----------
    // 和上面那格同一个形状。★ itemData 存的是 **int**（最大 1 GiB = 1073741824，装得下），
    // 读的时候再转回 qint64 —— 别在这里用 toLongLong 之后又 findData(int)，两边对不上
    // 就会"盘上有值、框里却停在第一项"。
    QComboBox *speedLimitCombo = m_ui->getDownloadSpeedLimitCombo();
    const QList<qint64> speedPresets = DownloadSpeedLimit::presets();
    for (qint64 value : speedPresets) {
        speedLimitCombo->addItem(downloadSpeedLimitChoiceText(value), int(value));
    }
    {
        const qint64 limit = m_settings->downloadSpeedLimit();
        // 手改过配置、落在合法区间里的表外值：补一格（理由和上面并发数那条一样）。
        if (!speedPresets.contains(limit)) {
            speedLimitCombo->addItem(
                tr("%1（自定义）").arg(downloadSpeedLimitChoiceText(limit)), int(limit));
        }
        selectByEnumData(speedLimitCombo, int(limit));
    }

    // ---------- 「代理」 ----------
    // 三档那个表在 DownloadProxy.hpp（**唯一出处**）；itemData 存 int(枚举)。
    // 手动地址那一格只在「手动」档露出来（藏起来时连位置都不占 —— 它是这一行里的第二块，
    // 露着的话另外两档会白白多出一格空白输入框）。
    QComboBox *proxyCombo = m_ui->getDownloadProxyCombo();
    for (DownloadProxy::Mode mode : DownloadProxy::modes()) {
        proxyCombo->addItem(downloadProxyChoiceText(mode), int(mode));
    }
    selectByEnumData(proxyCombo, int(m_settings->proxyMode()));
    m_ui->getDirectTexturesCheck()->setChecked(m_settings->allowDirectTextures());
    m_skinStore->setAllowDirectTextures(m_settings->allowDirectTextures());
    {
        QLineEdit *manual = m_ui->getDownloadProxyManualEdit();
        manual->setText(m_settings->proxyManualText());
        manual->setVisible(m_settings->proxyMode() == DownloadProxy::Mode::Manual);
    }

    // CurseForge 的 API key（同一个「下载源」组里）。信号已经被上面那几个 blocker 挡上了。
    m_ui->getCurseForgeApiKeyEdit()->setText(m_settings->curseForgeApiKey());

    // 「下载新模组时直接放进当前实例」。默认值同样只有 LauncherSettings
    // 那一处出处（默认勾上）—— 这里不写任何默认，灌的就是盘上那份。
    m_ui->getDownloadAutoIntoInstanceCheck()->setChecked(m_settings->downloadAutoIntoInstance());
    // 「下载缺前置时提醒」。同一个做法：不在这儿写默认。
    m_ui->getWarnMissingDependenciesCheck()->setChecked(m_settings->warnMissingDependencies());

    // ---------- 「自动清理旧备份」（启动器数据，#519）----------
    // 挡信号：灌的是盘上那份，不挡的话 setChecked 会当成用户改了一次、又落一次盘。
    {
        QCheckBox *autoClean = m_ui->getAutoCleanProgramBackupsCheck();
        if (autoClean != nullptr) {
            const QSignalBlocker blockAutoClean(autoClean);
            autoClean->setChecked(m_settings->autoCleanProgramBackups());
        }
    }

    // NOTE: 「版本名格式」那四个勾（UI 问题 #14）撤掉了，这里没有要灌的那一格。

    // 下载源得立刻交给发请求的那一层：构造函数里紧接着的
    // fetchAvailableVersions() 就会走它。
    syncDownloadSource();
    // 「同时最多下几个」同理：不等用户去设置页改，开机那一刻就按盘上那一档发请求。
    syncDownloadConcurrency();
    // 「下载速度上限」同理：开机那一刻就按盘上那一档压着（0 = 不限）。
    syncDownloadSpeedLimit();
    // 「代理」同理：**这是要在任何请求发出去之前装的** —— 别的几项只影响下载器，
    // 这一项是进程级的（版本清单、皮肤、资源搜索全走它）。
    syncDownloadProxy();
    // CurseForge 那两项同理（虽然要等到导入整合包才用得上）。
    syncCurseForgeSettings();
}

void MainWindow::updateJavaPathLabel() {
    m_javaSettingsController->updatePathLabel();
}

void MainWindow::scanLocalJava() {
    m_javaSettingsController->refreshList();
}

void MainWindow::applyDetectedJavaVersions(const QMap<int, QString> &versions) {
    m_javaSettingsController->applyDetected(versions);
}

void MainWindow::refreshJavaList() {
    m_javaSettingsController->refreshList();
}

void MainWindow::onMainTabChanged() {
    updateBottomBar();
    if (m_ui->getTabWidget()->currentIndex() == MainWindowUI::settingsTabIndex()) {
        refreshJavaList();
        refreshMemoryUi();
    }
}

void MainWindow::openJavaManage() {
    runWhenOverlayFree([this] { openJavaManageNow(); });
}

void MainWindow::openJavaManageNow() {
    m_javaSettingsController->openManagePage();
}

void MainWindow::pushJavaRowsToPage() {
    // JavaSettingsController owns and refreshes the page now.
}

void MainWindow::onJavaUseAuto() {
    m_javaSettingsController->useAuto();
}

void MainWindow::onJavaUseRuntime(int major) {
    m_javaSettingsController->useRuntime(major);
}

void MainWindow::onJavaDetectRequested() {
    m_javaSettingsController->detect();
}

void MainWindow::onJavaDownloadRequested(int major) {
    m_javaSettingsController->download(major);
}

void MainWindow::onJavaDownloadAllMissing() {
    m_javaSettingsController->downloadAllMissing();
}

void MainWindow::refreshMemoryUi() {
    m_javaSettingsController->refreshMemory();
}

void MainWindow::applyMemoryLimits(qint64 totalMb) {
    m_javaSettingsController->applyMemoryLimits(totalMb);
}

bool MainWindow::clampXmsToXmx(int xmxMb) {
    return m_javaSettingsController->clampXmsToXmx(xmxMb);
}

void MainWindow::onJavaWarnMismatchChanged() {
    m_javaSettingsController->setWarnMismatchFromUi();
}

void MainWindow::onMemoryChanged() {
    m_javaSettingsController->commitMemoryFromSpin();
}

void MainWindow::onMemorySliderMoved() {
    m_javaSettingsController->syncMemorySlider();
}

void MainWindow::onMemoryModeChanged() {
    m_javaSettingsController->setMemoryModeFromUi();
}

void MainWindow::onLauncherBehaviourChanged() {
    m_launcherPreferences->launcherBehaviourChanged();
}

namespace {

/// 「立即重启」：把这一份进程换成一份新的。
///
/// 参数照抄本进程那一份（`--acceptance-profile` 也在其中）—— 新进程起来的样子
/// 和用户这次打开时一样。
///
/// **先放目录锁、再起新进程**：锁的语义是「同一个游戏文件夹只允许一个窗口」
///（见 docs/features/DIRECTORY_SESSION_LOCK.md），旧进程不放锁的话，新进程会停在
/// 「启动器已在运行」那一屏 —— 那正是「重启之后进不去」的成因。
bool relaunchWithSameArguments() {
    const QString program = QCoreApplication::applicationFilePath();
    QStringList arguments = QCoreApplication::arguments();
    if (!arguments.isEmpty()) arguments.removeFirst();
    DirectorySessionLock::releaseAll();
    qint64 pid = 0;
    if (QProcess::startDetached(program, arguments, QDir::currentPath(), &pid)) {
        qInfo() << "[WTFML] 立即重启：新进程" << pid;  // i18n-ignore
        return true;
    }
    qWarning() << "[WTFML] 立即重启失败：起不来新进程" << program;  // i18n-ignore
    // 起不来就把锁拿回来：这一份窗还在跑，不能让它停在无锁状态。
    DirectorySessionLock::acquire(AppPaths::minecraftDir());
    DirectorySessionLock::acquire(FolderManager::defaultFolder());
    DirectorySessionLock::acquire(AppPaths::launcherDataDir());
    return false;
}

}  // namespace

void MainWindow::onLanguageChanged() {
    const QString setting = m_ui->getLanguageCombo()->currentData().toString();
    m_settings->setLanguage(setting);
    // 新档位算出来的语言和**现在跑的这一份**一样就只落盘：「跟随系统」与系统语言相同的具体
    // 语言之间切换（繁中系统上的「简体中文」、英文系统上的「English」），或者干脆选回当前
    // 那一档，都不必重启。否则弹一次「重启后生效」，用户点「稍后」后再选回来还是同一句提示。
    if (!UiLanguage::needsRestart(setting, QLocale::system().uiLanguages(),
                                  UiLanguage::isEnglish())) {
        return;
    }
    const int choice = InlineMessage::ask(m_ui->overlay(), MessageKind::Question, tr("界面语言"),
                                          tr("已保存为当前选择，重启启动器后生效。"),
                                          {tr("立即重启"), tr("稍后")}, 0);
    if (choice != 0) return;
    if (m_multiplayer->roomOpen() && m_multiplayer->askQuit() != 0) return;
    m_multiplayer->shutdown();
    if (!relaunchWithSameArguments()) {
        InlineMessage::critical(m_ui->overlay(), tr("重启失败"),
                                tr("无法启动新的启动器进程，请手动关闭后重新打开。"));
        return;
    }
    // 新进程已经在路上了，这一份退出。走 quit() 而不是 close()：关窗那一套会问
    // 「游戏还在跑，要不要收起启动器」，而这里不是那道问句的场合。
    QCoreApplication::quit();
}

namespace {

using CacheFileStamps = QHash<QString, QPair<qint64, qint64>>;  // 路径 → 大小、修改时间
struct CacheUsage {
    qsizetype count = 0;
    qint64 bytes = 0;
    QStringList failed;
    CacheFileStamps files;
};

// 打开页面时固定路径。皮肤目录同时存放手动导入的文件，盘点和清理共用同一份文件名白名单。
struct AppearanceCache {
    QStringList dirs{AppPaths::iconCacheDir(), AppPaths::instanceIconCacheDir(), AppPaths::serverCacheDir()};
    QString skins = AppPaths::skinsDir();

    CacheUsage inspect(const CacheFileStamps *confirmed = nullptr) const {
        static const QRegularExpression cachedSkin(
            QStringLiteral(R"(\A(?:[0-9a-f]{40}\.png|profile-[0-9a-f]{32}\.json|default-[0-9a-f]{32}-.+\.png)\z)"));
        CacheUsage result;
        QStringList pending = dirs;
        pending.append(skins);
        while (!pending.isEmpty()) {
            const QString path = pending.takeLast();
            if (path.isEmpty() || !IsolatedProfile::safeDirectoryPath(path)) {
                result.failed.append(QDir::toNativeSeparators(path));
                continue;
            }
            const QDir dir(path);
            const bool skinDir = path == skins;
            bool failed = false;
            for (const QFileInfo &file : dir.entryInfoList(QDir::AllEntries | QDir::Hidden |
                                                           QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Unsorted)) {
                if (file.isJunction() || file.isSymLink()) continue;
                if (!skinDir && file.isDir()) pending.append(file.absoluteFilePath());
                if (!file.isFile() || (skinDir && !cachedSkin.match(file.fileName()).hasMatch())) continue;
                const qint64 bytes = file.size();
                const auto filePath = file.absoluteFilePath();
                const auto stamp = qMakePair(bytes, file.lastModified().toMSecsSinceEpoch());
                if (confirmed) {
                    // 盘点后补下载的文件不在确认范围内，即便它用了相同的缓存名。
                    const auto seen = confirmed->constFind(filePath);
                    if (seen == confirmed->cend() || seen.value() != stamp) continue;
                    if (!AppPaths::ordinaryMigrationPath(filePath) || !QFile::remove(filePath)) {
                        failed |= QFileInfo::exists(filePath);
                        continue;
                    }
                } else {
                    result.files.insert(filePath, stamp);
                }
                ++result.count;
                result.bytes += bytes;
            }
            if (failed) result.failed.append(QDir::toNativeSeparators(path));
        }
        return result;
    }
};

struct StorageInventory {
    CacheUsage appearance;
    LauncherCacheJanitor::PromptPlan plan;
};

/// 一份清单合计多少字节。
qint64 sumCacheBytes(const QList<LauncherCacheJanitor::Item> &items) {
    qint64 total = 0;
    for (const LauncherCacheJanitor::Item &item : items) total += item.bytes;
    return total;
}

/// 清单按类别折成几行「类别：N 项，大小」。
QString cacheCategorySummary(const QList<LauncherCacheJanitor::Item> &items) {
    static const LauncherCacheJanitor::Category order[] = {
        LauncherCacheJanitor::Category::AgentWorkspace,
        LauncherCacheJanitor::Category::StaleStaging,
        LauncherCacheJanitor::Category::OldReport};
    QStringList lines;
    for (const LauncherCacheJanitor::Category category : order) {
        int count = 0;
        qint64 bytes = 0;
        for (const LauncherCacheJanitor::Item &item : items) {
            if (item.category != category) continue;
            ++count;
            bytes += item.bytes;
        }
        if (count == 0) continue;
        lines.append(QCoreApplication::translate("MainWindow", "%1：%2 项，%3")
                         .arg(LauncherCacheJanitor::categoryLabel(category))
                         .arg(count)
                         .arg(BackupFiles::sizeText(bytes)));
    }
    return lines.join(QLatin1Char('\n'));
}

}  // namespace

LauncherCacheJanitor::Options MainWindow::cacheJanitorOptions() const {
    LauncherCacheJanitor::Options options;
    // 备份 / 还原任务在跑：两类备份一条都不动。
    options.backupBusy = m_backupController != nullptr && m_backupController->busy();
    // 谁在跑、谁在被改：和启动 / 删除读的是同一份名单（`installingVersionIds()` 是唯一出处）。
    options.busyInstanceIds = installingVersionIds();
    options.busyInstanceIds.unite(runningVersionIds());
    if (m_gameSessionController != nullptr) {
        options.busyInstanceIds.unite(m_gameSessionController->startingVersionIds());
    }
    if (m_launchController != nullptr && !m_launchController->startingVersionId().isEmpty()) {
        options.busyInstanceIds.insert(m_launchController->startingVersionId());
    }
    if (m_agentController != nullptr) options.protectedSessionId = m_agentController->currentSessionId();
    options.autoCleanProgramBackups = m_settings->autoCleanProgramBackups();
    return options;
}

void MainWindow::onAutoCleanProgramBackupsChanged() {
    QCheckBox *check = m_ui->getAutoCleanProgramBackupsCheck();
    if (check == nullptr) return;
    m_settings->setAutoCleanProgramBackups(check->isChecked());
}

void MainWindow::onManageStorage() {
    using Items = QList<LauncherCacheJanitor::Item>;
    const QString gameDir = AppPaths::minecraftDir();
    const AppearanceCache appearance;
    auto *page = new StoragePage(QDir::toNativeSeparators(gameDir));
    connect(page, &QDialog::finished, page, &QObject::deleteLater);
    if (!m_ui->overlay()->showPage(page, tr("管理存储空间"), MainWindowUI::settingsTabIndex())) {
        delete page;
        return;
    }

    const auto inventory = std::make_shared<StorageInventory>();
    const auto scan = [this, gameDir, appearance, page, inventory] {
        if (gameDir != AppPaths::minecraftDir()) {
            page->setBusy(tr("请重新打开存储空间页。"));
            return;
        }
        page->setBusy(tr("正在统计可清理的空间…"));
        const auto options = cacheJanitorOptions();
        auto *watcher = new QFutureWatcher<StorageInventory>(page);
        connect(watcher, &QFutureWatcher<StorageInventory>::finished, page, [watcher, page, inventory] {
            *inventory = watcher->result();
            watcher->deleteLater();
            const auto &cache = inventory->appearance;
            page->setUsage(StoragePage::Appearance, cache.count, BackupFiles::sizeText(cache.bytes));
            const auto &plan = inventory->plan;
            const auto show = [page](StoragePage::Kind kind, const Items &items) {
                page->setUsage(kind, items.size(), BackupFiles::sizeText(sumCacheBytes(items)));
            };
            show(StoragePage::Temporary, plan.safe);
            // 复用盘点结果。只读展示来源实例和副本时间，不再遍历目录，也不需要先点清理。
            if (!plan.safe.isEmpty()) {
                QStringList lines{cacheCategorySummary(plan.safe)};
                for (const auto &item : plan.safe) {
                    if (item.category != LauncherCacheJanitor::Category::AgentWorkspace) continue;
                    lines.append(tr("%1  ·  %2 的测试副本  ·  %3")
                        .arg(item.lastTouched.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm")),
                             item.instanceId.simplified(), BackupFiles::sizeText(item.bytes)));
                }
                auto *box = page->breakdown;
                box->setPlainText(lines.join(QLatin1Char('\n')));
                box->setFixedHeight(qMin(6, box->blockCount()) * box->fontMetrics().lineSpacing() + 28);
                box->show();
            }
            show(StoragePage::Snapshots, plan.snapshots);
            show(StoragePage::Files, plan.filesBackups);
            show(StoragePage::Rollback, plan.rollback);
            page->skipped->setText(tr("查看 %1 份受保护的备份").arg(plan.skipped.size()));
            page->skipped->setVisible(!plan.skipped.isEmpty());
            page->status->setText(cache.failed.isEmpty() ? QString() :
                tr("已跳过无法访问的缓存目录或链接。\n%1").arg(cache.failed.join(QLatin1Char('\n'))));
            page->refresh->setEnabled(true);
        });
        watcher->setFuture(QtConcurrent::run([appearance, gameDir, options] {
            return StorageInventory{appearance.inspect(), LauncherCacheJanitor::planForPrompt(
                LauncherCacheJanitor::scan(gameDir, options))};
        }));
    };
    connect(page->refresh, &QPushButton::clicked, page, scan);
    connect(page->skipped, &QPushButton::clicked, page, [this, inventory] {
        QStringList lines;
        for (const auto &item : inventory->plan.skipped) lines.append(tr("%1：%2").arg(item.id, item.reason));
        InlineMessage::information(m_ui->overlay(), tr("以下备份未清理"),
                                   tr("这些备份这次没有动：\n\n%1").arg(lines.join(QLatin1Char('\n'))));
    });

    // 提示框会运行嵌套事件循环，确认后再检查目录和活动实例。只向后端传入这一次选择的类别。
    const auto clean = [this, page = QPointer<StoragePage>(page), scan, gameDir, appearance, inventory](
                           const QString &title, const QString &text, const QString &accept,
                           Items chosen, bool local = false) {
        const CacheFileStamps files = local ? inventory->appearance.files : CacheFileStamps{};
        const qsizetype approved = local ? files.size() : chosen.size();
        if (!approved) return;
        if (gameDir != AppPaths::minecraftDir()) {
            page->setBusy(tr("请重新打开存储空间页。"));
            return;
        }
        const int choice = InlineMessage::ask(m_ui->overlay(), MessageKind::Question, title, text,
                                               {accept, tr("取消")}, 1, local ? -1 : 0);
        if (choice != 0 || !page) return;
        if (gameDir != AppPaths::minecraftDir()) {
            page->setBusy(tr("请重新打开存储空间页。"));
            InlineMessage::warning(m_ui->overlay(), tr("游戏目录已切换"), tr("请重新打开存储空间页。"));
            return;
        }
        page->setBusy(tr("正在清理…"));
        auto *button = m_ui->getManageStorageButton();
        button->setEnabled(false);
        const auto options = cacheJanitorOptions();
        auto *watcher = new QFutureWatcher<CacheUsage>(this);
        connect(watcher, &QFutureWatcher<CacheUsage>::finished, this, [this, watcher, page, button, scan, approved] {
            const auto result = watcher->result();
            watcher->deleteLater();
            button->setEnabled(true);
            if (!page) return;
            scan();
            if (!page->isVisible()) return;
            if (result.failed.isEmpty()) {
                QString summary = tr("已清理 %1 项，释放 %2。").arg(result.count).arg(BackupFiles::sizeText(result.bytes));
                if (result.count < approved)
                    summary += QLatin1Char('\n') + tr("另有 %1 项已变化、已不存在或正在使用，已跳过。").arg(approved - result.count);
                InlineMessage::information(m_ui->overlay(), tr("清理完成"), summary);
            } else {
                InlineMessage::warning(m_ui->overlay(), tr("部分缓存未清理"),
                    tr("以下目录无法清理。检查目录权限和占用后重试。\n\n%1")
                        .arg(result.failed.join(QLatin1Char('\n'))));
            }
        });
        watcher->setFuture(QtConcurrent::run([gameDir, appearance, chosen, options, local, files] {
            if (local) return appearance.inspect(&files);
            const auto result = LauncherCacheJanitor::clean(gameDir, chosen, options);
            return CacheUsage{result.removed.size(), result.freedBytes, result.failed, {}};
        }));
    };
    connect(page->rows[StoragePage::Appearance].action, &QPushButton::clicked, page, [clean] {
        clean(tr("清除缓存"), tr("清除启动器共用的外观缓存及此游戏目录的图标、服务器状态缓存？手动导入的皮肤会保留。"),
              tr("清除缓存"), {}, true);
    });
    connect(page->rows[StoragePage::Temporary].action, &QPushButton::clicked, page, [clean, inventory] {
        const auto &items = inventory->plan.safe;
        clean(tr("清理缓存"), tr("将清理 %1 项缓存，释放 %2。\n\n%3")
            .arg(items.size()).arg(BackupFiles::sizeText(sumCacheBytes(items)), cacheCategorySummary(items)), tr("清理缓存"), items);
    });
    connect(page->rows[StoragePage::Snapshots].action, &QPushButton::clicked, page, [clean, inventory] {
        const auto &items = inventory->plan.snapshots;
        clean(tr("删除实例快照"), tr("删除 %1 份实例快照（%2）？删除后无法用它们还原实例。")
            .arg(items.size()).arg(BackupFiles::sizeText(sumCacheBytes(items))), tr("删除快照"), items);
    });
    connect(page->rows[StoragePage::Files].action, &QPushButton::clicked, page, [clean, inventory] {
        const auto &items = inventory->plan.filesBackups;
        clean(tr("删除智能体备份"), tr("删除 %1 份智能体文件备份（%2）？删除后对应的写入、修复和安装无法撤销。")
            .arg(items.size()).arg(BackupFiles::sizeText(sumCacheBytes(items))), tr("删除备份"), items);
    });
    connect(page->rows[StoragePage::Rollback].action, &QPushButton::clicked, page, [clean, inventory] {
        const auto &items = inventory->plan.rollback;
        clean(tr("删除回滚数据"), tr("删除 %1 项升级回滚数据（%2）？删除后无法回滚这些原地升级。")
            .arg(items.size()).arg(BackupFiles::sizeText(sumCacheBytes(items))), tr("删除回滚数据"), items);
    });
    scan();
}

void MainWindow::onOpenFirstRunTest() {
    const QString profile = IsolatedProfile::launchFirstRun();
    if (profile.isEmpty()) {
        InlineMessage::warning(m_ui->overlay(), tr("无法打开测试窗口"),
                               tr("请检查系统临时目录是否允许写入，并确认启动器可以再次运行。"));
        return;
    }
    appendLog(tr("首次使用测试目录：%1").arg(QDir::toNativeSeparators(profile)));
}

void MainWindow::onDownloadSourceChanged() {
    m_launcherPreferences->downloadSourceChanged();
}

void MainWindow::onDownloadConcurrencyChanged() {
    m_launcherPreferences->downloadConcurrencyChanged();
}

void MainWindow::onDownloadSpeedLimitChanged() {
    m_launcherPreferences->downloadSpeedLimitChanged();
}

void MainWindow::onDownloadProxyModeChanged() {
    m_launcherPreferences->downloadProxyModeChanged();
}

void MainWindow::onDownloadProxyManualChanged() {
    m_launcherPreferences->downloadProxyManualChanged();
}

void MainWindow::onDownloadAutoIntoInstanceChanged() {
    m_launcherPreferences->downloadAutoIntoInstanceChanged();
}

void MainWindow::onWarnMissingDependenciesChanged() {
    m_launcherPreferences->warnMissingDependenciesChanged();
}

void MainWindow::onGameLogWindowModeChanged() {
    m_launcherPreferences->gameLogWindowModeChanged();
}

void MainWindow::onServerConsoleStyleChanged() {
    m_launcherPreferences->serverConsoleStyleChanged();
}

void MainWindow::onServerConsoleBehaviorChanged() {
    m_launcherPreferences->serverConsoleBehaviorChanged();
}

void MainWindow::onDailyQuoteChanged() {
    // 开关本身就是这一项的全部语义：落盘（控制器里一并写）+ 立刻生效。关掉会掐掉在飞的
    // 请求并把主页那一行收起来（不占位）；打开会按当前日期重来一遍（有缓存就不问网络）。
    m_dailyQuote->setEnabled(m_ui->getDailyQuoteCheck()->isChecked());
}

void MainWindow::onWarnDuplicateLaunchChanged() {
    m_launcherPreferences->warnDuplicateLaunchChanged();
}

void MainWindow::onWarnWorldLossChanged() {
    m_launcherPreferences->warnWorldLossChanged();
}

void MainWindow::onProcessPriorityChanged() {
    m_launcherPreferences->processPriorityChanged();
}

void MainWindow::onGameWindowSizeChanged() {
    m_launcherPreferences->gameWindowSizeChanged();
}

void MainWindow::onGameWindowModeChanged() {
    m_launcherPreferences->gameWindowModeChanged();
}

void MainWindow::updateGameWindowSizeEnabled() {
    m_launcherPreferences->updateGameWindowSizeEnabled();
}
// ---------------------------------------------------------------------------
// 「背景图」那一节（设置页「个性化」）
// ---------------------------------------------------------------------------
// 主页左栏可以自定义图像，其他页面的背景也能换图。
//
// 这一节动的是**主题规格**（`ui/Theme.hpp`），不是 LauncherSettings —— 主题另有一组
// QSettings 键（`Theme/…`），落盘/读盘都走 `Theme::save()` / `Theme::load()`，而启动时
// 铺开那一次在 `src/main.cpp` 里。所以这边改完的顺序是固定的三步：
// **改进内存里那份规格 → 落盘 → `Theme::apply()` 立刻铺开**（少最后一步就是"改了没生效，
// 下次启动才出现"，那是这一节最要命的失败模式）。

void MainWindow::onThemeImageChooseClicked(int index) {
    m_themeSettingsController->chooseImage(index);
}

void MainWindow::onThemeImageClearClicked(int index) {
    m_themeSettingsController->clearImage(index);
}

void MainWindow::onThemeImageFitChanged(int index) {
    m_themeSettingsController->changeImageFit(index);
}

void MainWindow::onThemeImageOpacityChanged(int index) {
    m_themeSettingsController->changeImageOpacity(index);
}

void MainWindow::setThemePartImage(const QString &partKey, const QString &imagePath,
                                   const QString &imageName, int fit, int opacity) {
    m_themeSettingsController->setPartImage(partKey, imagePath, imageName, fit, opacity);
}

void MainWindow::refreshThemeImageRows() {
    m_themeSettingsController->refresh();
}

void MainWindow::applyThemeSpec(const Theme::Spec &spec) {
    m_themeSettingsController->applySpec(spec);
}

void MainWindow::refreshThemeControls() {
    m_themeSettingsController->refresh();
}

void MainWindow::onThemePresetChanged() {
    m_themeSettingsController->changePreset();
}

void MainWindow::onThemeAccentClicked() {
    m_themeSettingsController->chooseAccent();
}

void MainWindow::onThemeAccentResetClicked() {
    m_themeSettingsController->resetAccent();
}

void MainWindow::onThemeSemanticClicked(int index) {
    m_themeSettingsController->chooseSemantic(index);
}

void MainWindow::onThemeSemanticResetClicked() {
    m_themeSettingsController->resetSemantic();
}

void MainWindow::onThemeResetAllClicked() {
    m_themeSettingsController->resetAll();
}

void MainWindow::onThemeExportClicked() {
    m_themeSettingsController->exportTheme();
}

void MainWindow::onThemeImportClicked() {
    m_themeSettingsController->importTheme();
}

void MainWindow::onThemeTextOpacityChanged(int value) {
    m_themeSettingsController->changeTextOpacity(value);
}

void MainWindow::syncDownloadSource() {
    m_launcherPreferences->syncDownloadSource();
}

void MainWindow::syncDownloadConcurrency() {
    m_launcherPreferences->syncDownloadConcurrency();
}

void MainWindow::syncDownloadSpeedLimit() {
    m_launcherPreferences->syncDownloadSpeedLimit();
}

void MainWindow::syncDownloadProxy() {
    m_launcherPreferences->syncDownloadProxy();
}

void MainWindow::syncCurseForgeSettings() {
    m_launcherPreferences->syncCatalogCredentials();
}

void MainWindow::onCurseForgeApiKeyEdited() {
    m_launcherPreferences->curseForgeApiKeyEdited();
    // 兼容检查那条路读的是同一份设置（用户改完立刻生效，不用重启）。
    if (m_presetController != nullptr) {
        m_presetController->setCurseForgeApiKey(m_settings->curseForgeApiKey());
    }
}

void MainWindow::setupLauncherUpdates(LauncherUpdaterConfig config) {
    using Preferences = LauncherPreferencesController;
    m_launcherUpdater = new LauncherUpdater(this, std::move(config));
    if (!m_launcherUpdater->isSupported()) {
        // 不能自己换自己的构建只查一下 GitHub 发布接口，给发布页链接。
        connect(m_launcherPreferences, &Preferences::updateCheckRequested, m_launcherPreferences,
                &Preferences::checkLauncherUpdate);
        return;
    }
    connect(m_launcherUpdater, &LauncherUpdater::statusChanged, this,
            [this] { m_ui->setLauncherUpdateStatus(m_launcherUpdater->status()); });
    connect(m_launcherUpdater, &LauncherUpdater::updateApplied, this, &MainWindow::notifyLauncherUpdateApplied);
    connect(m_launcherUpdater, &LauncherUpdater::updateRolledBack, this,
            &MainWindow::notifyLauncherUpdateRolledBack);
    connect(m_launcherPreferences, &Preferences::updateCheckRequested, m_launcherUpdater, &LauncherUpdater::check);
    connect(m_launcherPreferences, &Preferences::updateDownloadRequested, m_launcherUpdater,
            &LauncherUpdater::download);
    connect(m_launcherPreferences, &Preferences::launcherUpdateModeChanged, m_launcherUpdater,
            &LauncherUpdater::setMode);
    connect(m_launcherPreferences, &Preferences::updateRestartRequested, this, [this] {
        // closeEvent() 看这一位决定留不留实时日志窗，所以先置真再关。
        m_launcherUpdater->setRestartAfterExit(true);
        // 合雾动画期间 close() 也回假，那是正在关；除此之外的假都是玩家取消了。
        if (!close() && m_closeFog != WindowMotion::CloseFog::Running) m_launcherUpdater->setRestartAfterExit(false);
    });
    m_launcherUpdater->setMode(m_settings->launcherUpdateMode());
}

void MainWindow::showUpdateNotice(const QString &text) {
    if (isVisible()) showStartNotice(text);
    else m_pendingUpdateNotice = text;  // 显示时由 eventFilter() 补上
}

void MainWindow::notifyLauncherUpdateApplied(const QString &version) {
    showUpdateNotice(tr("启动器已更新至 %1。").arg(version));
}

void MainWindow::notifyLauncherUpdateRolledBack(const QString &version) {
    showUpdateNotice(tr("新版本 %1 无法启动，已恢复原版本。").arg(version));
}

void MainWindow::onApplyExtraJvmArgsClicked() {
    m_launcherPreferences->applyExtraJvmArgs();
}

void MainWindow::onGarbageCollectorChanged() {
    m_launcherPreferences->garbageCollectorChanged();
}

void MainWindow::onApplyLaunchWrapper() {
    m_launcherPreferences->applyLaunchWrapper(m_ui->getLaunchWrapperEdit()->text());
}
